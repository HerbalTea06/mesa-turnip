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

#include <qcdx_escape.h>
#include <msm_drm_k.h>

struct wddm_submit_storage {
   D3DKMT_HANDLE handles[3][QCDX_MAX_SUBMIT_BOS];
   drm_msm_gem_submit_bo buffers[QCDX_MAX_SUBMIT_BOS];
   drm_msm_gem_submit_cmd cmds[TU_WDDM_MAX_IBS];
};

struct tu_wddm_device {
   D3DKMT_HANDLE adapter;
   D3DKMT_HANDLE device;
   D3DKMT_CREATEPAGINGQUEUE paging;
   D3DKMT_HANDLE contexts[2];
   D3DKMT_HANDLE pending_context;
   uint32_t compute_node;
   std::mutex submit_mutex;
   std::mutex residency_mutex;
   std::unique_ptr<wddm_submit_storage> storage;
   D3DKMT_HANDLE *cached_allocations = nullptr;
   uint32_t cached_count = 0;
   std::atomic<uint64_t> trim_serial{0};
   void *trim_handle = nullptr;
   uint32_t pending_fence = 0;
   uint32_t active_count = 0;
   uint64_t active_serial = 0;
   D3DKMT_HANDLE *active_allocations = nullptr;
   uint64_t minimum_address;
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

static void
wddm_log_failure(const char *step, uint64_t size, int64_t status)
{
   char message[192];
   snprintf(message, sizeof(message),
            "qcdx: %s size 0x%llx returned 0x%llx\n", step,
            static_cast<unsigned long long>(size), static_cast<unsigned long long>(status));
   OutputDebugStringA(message);
}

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
   NTSTATUS status = D3DKMTEscape(&escape);
   if (!wddm_device_status(device, status)) {
      if (status == STATUS_NO_MEMORY || status == STATUS_INSUFFICIENT_RESOURCES ||
          status == STATUS_GRAPHICS_NO_VIDEO_MEMORY || status == STATUS_GRAPHICS_ALLOCATION_BUSY ||
          status == STATUS_GRAPHICS_TRY_AGAIN_LATER || status == STATUS_GRAPHICS_TRY_AGAIN_NOW)
         return -12;
      return -5;
   }
   if (packet.magic != QCDX_ESC_MAGIC || packet.nr != nr || packet.size != sizeof(T))
      return -5;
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
   adapter->aperture_size = uint64_t(caps.reserved[0]) | (uint64_t(caps.reserved[1]) << 32);
   if (!adapter->aperture_size)
      adapter->aperture_size = UINT64_C(0x80000000);
   if (adapter->aperture_size < TU_WDDM_MAX_BO_SIZE || adapter->aperture_size > adapter->va_size)
      return VK_ERROR_INCOMPATIBLE_DRIVER;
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
   if (wddm_device_status(*device, status))
      return true;
   wddm_log_failure("evict allocations", count, status);
   return false;
}

static void APIENTRY
wddm_trim(D3DKMT_TRIMNOTIFICATION *notification)
{
   auto *device = static_cast<tu_wddm_device *>(notification->Context);
   device->trim_serial.fetch_add(1, std::memory_order_acq_rel);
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
      return VK_SUCCESS;
   auto *completed = static_cast<volatile LONG64 *>(device->paging.FenceValueCPUVirtualAddress);
   if (completed && uint64_t(ReadAcquire64(completed)) >= fence)
      return VK_SUCCESS;

   D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
   wait.hDevice = device->device;
   wait.ObjectCount = 1;
   wait.ObjectHandleArray = &device->paging.hSyncObject;
   wait.FenceValueArray = &fence;
   NTSTATUS status = D3DKMTWaitForSynchronizationObjectFromCpu(&wait);
   if (!wddm_device_status(*device, status)) {
      wddm_log_failure("wait paging fence", fence, status);
      return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   return VK_SUCCESS;
}

VkResult
tu_wddm_bo_destroy(tu_wddm_device *device, tu_wddm_bo *bo)
{
   tu_wddm_bo owned = *bo;
   *bo = {};
   VkResult result = VK_SUCCESS;
   if (owned.allocation) {
      std::lock_guard<std::mutex> lock(device->residency_mutex);
      auto *cached = device->cached_allocations;
      if (device->cached_count) {
         auto *end = cached + device->cached_count;
         auto *entry = std::find(cached, end, owned.allocation);
         if (entry != end) {
            wddm_evict(device, entry, 1);
            std::move(entry + 1, end, entry);
            --device->cached_count;
         }
      }
   }

   if (owned.iova) {
      D3DKMT_FREEGPUVIRTUALADDRESS release = {};
      release.hAdapter = device->adapter;
      release.BaseAddress = owned.iova;
      release.Size = (uint64_t(owned.size) + 65535) & ~UINT64_C(65535);
      NTSTATUS status = D3DKMTFreeGpuVirtualAddress(&release);
      if (!wddm_device_status(*device, status)) {
         wddm_log_failure("free GPU virtual address", owned.size, status);
         result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
   }

   if (owned.allocation) {
      D3DKMT_DESTROYALLOCATION2 release = {};
      release.hDevice = device->device;
      release.Flags.SynchronousDestroy = 1;
      release.AllocationCount = 1;
      release.phAllocationList = &owned.allocation;
      NTSTATUS status = D3DKMTDestroyAllocation2(&release);
      if (!wddm_device_status(*device, status)) {
         wddm_log_failure("destroy VidMm allocation", owned.size, status);
         return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
   }

   if (owned.map) {
      qcdx_mmap mapping = {};
      mapping.addr = reinterpret_cast<uintptr_t>(owned.map);
      int err = wddm_escape(*device, QCDX_NR_MUNMAP, &mapping);
      if (err) {
         wddm_log_failure("unmap BO backing", owned.size, err);
         result = VK_ERROR_MEMORY_MAP_FAILED;
      }
   }
   if (owned.handle) {
      drm_gem_close close = {};
      close.handle = owned.handle;
      int err = wddm_escape(*device, QCDX_NR_GEM_CLOSE, &close);
      if (err) {
         wddm_log_failure("close BO backing", owned.size, err);
         result = VK_ERROR_MEMORY_MAP_FAILED;
      }
   }

   return device->lost ? VK_ERROR_DEVICE_LOST : result;
}

static VkResult
wddm_bind_bo(tu_wddm_device *device, tu_wddm_bo *bo, bool gpu_read_only)
{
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
   NTSTATUS status = D3DKMTCreateAllocation2(&allocate);
   if (!wddm_device_status(*device, status)) {
      wddm_log_failure("create VidMm allocation", bo->size, status);
      return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   bo->allocation = info.hAllocation;

   D3DDDI_MAPGPUVIRTUALADDRESS map = {};
   map.hPagingQueue = device->paging.hPagingQueue;
   map.hAllocation = bo->allocation;
   map.MinimumAddress = device->minimum_address;
   map.SizeInPages = bo->size >> 12;
   map.Protection.Write = !gpu_read_only;
   map.Protection.Execute = 1;
   status = D3DKMTMapGpuVirtualAddress(&map);
   if (!wddm_device_status(*device, status)) {
      wddm_log_failure("map GPU virtual address", bo->size, status);
      return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   bo->iova = map.VirtualAddress;

   if (status == STATUS_PENDING || map.PagingFenceValue) {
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
tu_wddm_bo_create(tu_wddm_device *device, uint64_t size, tu_wddm_bo *out, bool gpu_read_only)
{
   *out = {};
   if (device->lost)
      return VK_ERROR_DEVICE_LOST;
   if (!size || size > TU_WDDM_MAX_BO_SIZE)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   drm_msm_gem_new request = {};
   request.size = (size + 4095) & ~UINT64_C(4095);
   request.flags = MSM_BO_WC | (gpu_read_only ? MSM_BO_GPU_READONLY : 0);
   if (wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_GEM_NEW, &request) != 0)
      return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;

   tu_wddm_bo bo = {};
   bo.handle = request.handle;
   bo.size = request.size;
   VkResult result = wddm_bind_bo(device, &bo, gpu_read_only);
   if (result != VK_SUCCESS) {
      VkResult cleanup = tu_wddm_bo_destroy(device, &bo);
      return cleanup == VK_SUCCESS ? result : cleanup;
   }

   *out = bo;
   return VK_SUCCESS;
}

static VkResult
wddm_execute(tu_wddm_device *device, D3DKMT_HANDLE context, drm_msm_gem_submit *batch, uint64_t address, uint32_t bytes)
{
   int err = wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_GEM_SUBMIT, batch, context);
   if (err == -12)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   if (err == -22 || err == -2 || err == -13)
      return VK_ERROR_INITIALIZATION_FAILED;
   if (err)
      return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_INITIALIZATION_FAILED;
   if (!batch->fence)
      return wddm_lose_device(device);

   qcdx_render_command ticket = {QCDX_ESC_MAGIC, QCDX_RENDER_SUBMIT_GPUVA, batch->fence, {0}};
   D3DKMT_SUBMITCOMMAND submit = {};
   submit.Commands = address;
   submit.CommandLength = bytes;
   submit.BroadcastContextCount = 1;
   submit.BroadcastContext[0] = context;
   submit.pPrivateDriverData = &ticket;
   submit.PrivateDriverDataSize = sizeof(ticket);
   NTSTATUS status = D3DKMTSubmitCommand(&submit);
   if (status != STATUS_SUCCESS) {
      wddm_device_status(*device, status);
      ticket.operation = QCDX_RENDER_SUBMIT;
      if (device->lost || wddm_escape(*device, QCDX_NR_CANCEL_SUBMIT, &ticket, context))
         return wddm_lose_device(device);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   device->pending_context = context;
   device->pending_fence = batch->fence;
   return VK_SUCCESS;
}

VkResult
tu_wddm_retire(tu_wddm_device *device)
{
   std::lock_guard<std::mutex> submit(device->submit_mutex);
   drm_msm_wait_fence wait = {};
   wait.fence = device->pending_fence;
   if (device->lost)
      return VK_ERROR_DEVICE_LOST;
   if (!wait.fence)
      return VK_SUCCESS;
   int err;
   do {
      err = wddm_escape(*device, DRM_COMMAND_BASE + DRM_MSM_WAIT_FENCE, &wait, device->pending_context);
   } while (err == -11 && tu_wddm_device_check_status(device) == VK_SUCCESS);
   if (err)
      return wddm_lose_device(device);

   std::lock_guard<std::mutex> residency(device->residency_mutex);
   uint32_t keep = device->trim_handle && device->active_serial == device->trim_serial.load(std::memory_order_acquire) ?
                   device->active_count : 0;
   if (!wddm_evict(device, device->active_allocations + keep, device->active_count - keep))
      keep = device->active_count;
   device->cached_allocations = device->active_allocations;
   device->cached_count = keep;
   device->pending_fence = 0;
   device->pending_context = 0;
   device->active_allocations = nullptr;
   device->active_count = 0;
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
   NTSTATUS status = D3DKMTGetDeviceState(&state);
   if (!wddm_device_status(*device, status)) {
      wddm_log_failure("query device execution state", state.ExecutionState, status);
      return device->lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
   }
   if (state.ExecutionState != D3DKMT_DEVICEEXECUTION_ACTIVE &&
       state.ExecutionState != D3DKMT_DEVICEEXECUTION_ERROR_OUTOFMEMORY) {
      wddm_log_failure("device execution fault", state.ExecutionState, status);
      return wddm_lose_device(device);
   }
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
               uint32_t bo_count, const tu_wddm_ib *ibs, uint32_t ib_count, bool compute)
{
   std::lock_guard<std::mutex> lock(device->submit_mutex);
   if (device->lost)
      return VK_ERROR_DEVICE_LOST;
   if (device->pending_fence)
      return VK_ERROR_INITIALIZATION_FAILED;
   if (!bos || !bo_count || bo_count > QCDX_MAX_SUBMIT_BOS || !ibs || !ib_count || ib_count > TU_WDDM_MAX_IBS)
      return VK_ERROR_INITIALIZATION_FAILED;

   if (!device->storage) {
      device->storage.reset(new (std::nothrow) wddm_submit_storage);
      if (!device->storage)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   auto &storage = *device->storage;
   /* Keep the cached handle list intact until residency reconciliation. */
   auto *allocations = device->cached_allocations == storage.handles[0] ?
                       storage.handles[1] : storage.handles[0];
   for (uint32_t i = 0; i < bo_count; ++i) {
      const tu_wddm_bo *bo = bos[i].bo;
      if (!bo || !bo->allocation || !bo->handle || !bo->iova)
         return VK_ERROR_INITIALIZATION_FAILED;
      storage.handles[2][i] = bo->allocation;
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

   auto *requested = storage.handles[2];
   std::sort(requested, requested + bo_count);
   uint64_t serial;
   uint32_t reused = 0;
   {
      std::lock_guard<std::mutex> residency(device->residency_mutex);
      serial = device->trim_serial.load(std::memory_order_acquire);
      auto *cached = device->cached_allocations;
      if (device->cached_count && serial != device->active_serial) {
         if (!wddm_evict(device, cached, device->cached_count))
            return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
         device->cached_count = 0;
      }
      if (device->cached_count)
         std::sort(cached, cached + device->cached_count);
      uint32_t previous = 0, pending = 0, missing = 0, discarded = 0;
      while (pending < bo_count || previous < device->cached_count) {
         if (previous == device->cached_count ||
             (pending < bo_count && requested[pending] < cached[previous])) {
            requested[missing++] = requested[pending++];
         } else if (pending == bo_count || cached[previous] < requested[pending]) {
            cached[discarded++] = cached[previous++];
         } else {
            allocations[reused++] = requested[pending++];
            ++previous;
         }
      }
      if (!wddm_evict(device, cached, discarded)) {
         std::copy_n(allocations, reused, cached + discarded);
         device->cached_count = discarded + reused;
         return device->lost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
      std::copy_n(requested, missing, allocations + reused);
      device->cached_count = 0;
   }

   D3DDDI_MAKERESIDENT resident = {};
   resident.hPagingQueue = device->paging.hPagingQueue;
   resident.NumAllocations = bo_count - reused;
   resident.AllocationList = allocations + reused;
   bool accepted = true;
   VkResult result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   if (resident.NumAllocations) {
      NTSTATUS status = D3DKMTMakeResident(&resident);
      accepted = wddm_device_status(*device, status);
      if (resident.NumAllocations > bo_count - reused)
         return wddm_lose_device(device);
      if (!accepted)
         wddm_log_failure("make resident, bytes to trim", resident.NumBytesToTrim, status);
      if (status == STATUS_PENDING || resident.PagingFenceValue) {
         result = wddm_wait_paging(device, resident.PagingFenceValue);
         if (result != VK_SUCCESS)
            accepted = false;
      }
   }
   if (result == VK_SUCCESS)
      result = VK_ERROR_OUT_OF_DEVICE_MEMORY;

   uint32_t active = reused + resident.NumAllocations;
   if (accepted && active == bo_count) {
      drm_msm_gem_submit batch = {};
      batch.flags = MSM_PIPE_3D0;
      batch.nr_bos = bo_count;
      batch.bos = reinterpret_cast<uintptr_t>(storage.buffers);
      batch.nr_cmds = ib_count;
      batch.cmds = reinterpret_cast<uintptr_t>(storage.cmds);
      batch.fence_fd = -1;
      uint64_t address = bos[ibs[0].bo_index].bo->iova + ibs[0].offset;
      std::atomic_thread_fence(std::memory_order_seq_cst);
      result = wddm_execute(device, device->contexts[compute], &batch, address, ibs[0].size);
   }
   if (result == VK_SUCCESS) {
      device->active_allocations = allocations;
      device->active_count = active;
      device->active_serial = serial;
   } else {
      std::lock_guard<std::mutex> residency(device->residency_mutex);
      if (!wddm_evict(device, allocations, active)) {
         device->cached_allocations = allocations;
         device->cached_count = active;
      }
   }
   return device->lost ? VK_ERROR_DEVICE_LOST : result;
}
