#include "tu_cs.h"
#include "tu_device.h"
#include "tu_queue.h"
#include "tu_wddm.h"

#include "util/os_time.h"
#include "vk_sync_timeline.h"

#include <memory>
#include <new>

struct wddm_bo {
   tu_bo base;
   tu_wddm_bo storage;
   list_head link;
   bool writable;
};

enum { TU_WDDM_MAX_INFLIGHT = 4 };

struct wddm_retirement {
   std::unique_ptr<tu_wddm_submit_bo[]> bos;
   uint32_t bo_count = 0, bo_capacity = 0;
   std::unique_ptr<HANDLE[]> events;
   uint32_t event_count = 0, event_capacity = 0;
   tu_wddm_ticket ticket = {};
   uint32_t serial = 0;
};

struct tu_wddm_backend {
   tu_wddm_device *device;
   list_head bos;
   unsigned bo_count;
   PTP_WORK worker;
   CRITICAL_SECTION submit_lock;
   CRITICAL_SECTION ring_lock;
   CONDITION_VARIABLE ring_cv;
   uint32_t head;
   uint32_t tail;
   uint32_t in_flight;
   bool retire_running;
   uint32_t serial;
   volatile LONG completed;
   wddm_retirement slots[TU_WDDM_MAX_INFLIGHT];
};

struct wddm_sync : vk_sync {
   HANDLE pending;
   HANDLE event;
};

static VkResult
sync_init(vk_device *, vk_sync *sync, uint64_t value)
{
   auto *s = static_cast<wddm_sync *>(sync);
   s->event = CreateEventW(nullptr, TRUE, value != 0, nullptr);
   if (!s->event)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   s->pending = CreateEventW(nullptr, TRUE, value != 0, nullptr);
   if (!s->pending) {
      CloseHandle(s->event);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   return VK_SUCCESS;
}

static void
sync_finish(vk_device *, vk_sync *sync)
{
   auto *s = static_cast<wddm_sync *>(sync);
   CloseHandle(s->event);
   CloseHandle(s->pending);
}

static VkResult
sync_signal(vk_device *device, vk_sync *sync, uint64_t)
{
   auto *s = static_cast<wddm_sync *>(sync);
   return SetEvent(s->pending) && SetEvent(s->event) ? VK_SUCCESS :
      vk_device_set_lost(device, "WDDM completion event signal failed");
}

static VkResult
sync_reset(vk_device *device, vk_sync *sync)
{
   auto *s = static_cast<wddm_sync *>(sync);
   return ResetEvent(s->pending) && ResetEvent(s->event) ? VK_SUCCESS :
      vk_device_set_lost(device, "WDDM completion event reset failed");
}

static VkResult
sync_wait(vk_device *device, vk_sync *sync, uint64_t, vk_sync_wait_flags flags, uint64_t deadline)
{
   auto *s = static_cast<wddm_sync *>(sync);
   HANDLE event = (flags & VK_SYNC_WAIT_PENDING) ? s->pending : s->event;
   for (;;) {
      if (vk_device_is_lost(device))
         return VK_ERROR_DEVICE_LOST;
      uint64_t now = os_time_get_nano();
      uint64_t ns = deadline > now ? deadline - now : 0;
      DWORD ms = DIV_ROUND_UP(MIN2(ns, UINT64_C(1000000000)), UINT64_C(1000000));
      DWORD result = WaitForSingleObject(event, ms);
      if (result == WAIT_OBJECT_0)
         return VK_SUCCESS;
      if (result != WAIT_TIMEOUT)
         return vk_device_set_lost(device, "WDDM completion event wait failed");
      if (ms == 1000 && vk_device_check_status(device) != VK_SUCCESS)
         return VK_ERROR_DEVICE_LOST;
      if (uint64_t(os_time_get_nano()) >= deadline)
         return VK_TIMEOUT;
   }
}

static const vk_sync_type wddm_sync_type = {
   .size = sizeof(wddm_sync),
   .features = vk_sync_features(VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_GPU_WAIT |
                                VK_SYNC_FEATURE_GPU_MULTI_WAIT | VK_SYNC_FEATURE_CPU_WAIT |
                                VK_SYNC_FEATURE_CPU_RESET | VK_SYNC_FEATURE_CPU_SIGNAL |
                                VK_SYNC_FEATURE_WAIT_PENDING),
   .init = sync_init,
   .finish = sync_finish,
   .signal = sync_signal,
   .reset = sync_reset,
   .wait = sync_wait,
};

static void CALLBACK
retire_submit(PTP_CALLBACK_INSTANCE, void *data, PTP_WORK);

static VkResult
device_init(tu_device *dev)
{
   auto *backend = new (std::nothrow) tu_wddm_backend{};
   if (!backend)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   VkResult result = tu_wddm_device_create(dev->physical_device->wddm_luid, &backend->device);
   if (result != VK_SUCCESS) {
      delete backend;
      return result;
   }
   backend->worker = CreateThreadpoolWork(retire_submit, dev, nullptr);
   if (!backend->worker) {
      tu_wddm_device_destroy(backend->device);
      delete backend;
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   list_inithead(&backend->bos);
   InitializeCriticalSection(&backend->submit_lock);
   InitializeCriticalSection(&backend->ring_lock);
   InitializeConditionVariable(&backend->ring_cv);
   dev->fd = -1;
   dev->wddm = backend;
   return VK_SUCCESS;
}

void
tu_wddm_drain(tu_wddm_backend *backend)
{
   EnterCriticalSection(&backend->ring_lock);
   while (backend->in_flight)
      SleepConditionVariableCS(&backend->ring_cv, &backend->ring_lock, INFINITE);
   LeaveCriticalSection(&backend->ring_lock);
   WaitForThreadpoolWorkCallbacks(backend->worker, FALSE);
}

static void
device_finish(tu_device *dev)
{
   tu_wddm_drain(dev->wddm);
   CloseThreadpoolWork(dev->wddm->worker);
   DeleteCriticalSection(&dev->wddm->ring_lock);
   DeleteCriticalSection(&dev->wddm->submit_lock);
   tu_wddm_device_destroy(dev->wddm->device);
   delete dev->wddm;
}

static VkResult
device_status(tu_device *dev)
{
   if (tu_wddm_device_check_status(dev->wddm->device) != VK_SUCCESS)
      return vk_device_set_lost(&dev->vk, "WDDM device lost");
   return VK_SUCCESS;
}

static VkResult
bo_init(tu_device *dev, vk_object_base *base, tu_bo **out, uint64_t size, uint64_t align,
        uint64_t client_iova, VkMemoryPropertyFlags mem_property, tu_bo_alloc_flags flags,
        tu_sparse_vma *lazy, const char *name)
{
   if (client_iova || (flags & TU_BO_ALLOC_REPLAYABLE))
      return VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS;
   if (flags & (TU_BO_ALLOC_SHAREABLE | TU_BO_ALLOC_DMABUF))
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   if (lazy)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   std::unique_ptr<wddm_bo> bo(new (std::nothrow) wddm_bo{});
   if (!bo)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   bool cpu_cached = (flags & TU_BO_ALLOC_CPU_CACHED) != 0 ||
                     (mem_property & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
   VkResult result = tu_wddm_bo_create(dev->wddm->device, size, &bo->storage,
                                       flags & TU_BO_ALLOC_GPU_READ_ONLY,
                                       cpu_cached);
   if (result != VK_SUCCESS)
      return result;
   bo->base.size = bo->storage.size;
   bo->base.iova = bo->storage.iova;
   if ((align && (bo->base.iova & (align - 1))) ||
       ((flags & TU_BO_ALLOC_NO_32B_ROLLOVER) && (bo->base.iova >> 32) != ((bo->base.iova + size - 1) >> 32))) {
      result = tu_wddm_bo_destroy(dev->wddm->device, &bo->storage);
      return result == VK_SUCCESS ? VK_ERROR_OUT_OF_DEVICE_MEMORY : result;
   }
   bo->base.gem_handle = bo->storage.handle;
   bo->base.map = bo->storage.map;
   bo->base.never_unmap = true;
   bo->base.refcnt = 1;
   bo->base.base = base;
   bo->base.name = tu_debug_bos_add(dev, size, name);
   bo->writable = !(flags & TU_BO_ALLOC_GPU_READ_ONLY);
   tu_dump_bo_init(dev, &bo->base);
   mtx_lock(&dev->bo_mutex);
   list_addtail(&bo->link, &dev->wddm->bos);
   ++dev->wddm->bo_count;
   mtx_unlock(&dev->bo_mutex);
   *out = &bo.release()->base;
   return VK_SUCCESS;
}

static bool
unreference_bo_locked(tu_device *dev, wddm_bo *bo)
{
   if (!p_atomic_dec_zero(&bo->base.refcnt))
      return false;
   list_del(&bo->link);
   --dev->wddm->bo_count;
   return true;
}

static void
destroy_bo(tu_device *dev, wddm_bo *bo)
{
   tu_dump_bo_del(dev, &bo->base);
   tu_debug_bos_del(dev, &bo->base);
   if (tu_wddm_bo_destroy(dev->wddm->device, &bo->storage) != VK_SUCCESS)
      vk_device_set_lost(&dev->vk, "WDDM buffer teardown failed");
   delete bo;
}

static void
bo_finish(tu_device *dev, tu_bo *base)
{
   auto *bo = container_of(base, wddm_bo, base);
   mtx_lock(&dev->bo_mutex);
   bool last = unreference_bo_locked(dev, bo);
   mtx_unlock(&dev->bo_mutex);
   if (last)
      destroy_bo(dev, bo);
}

static void
finish_retirement(tu_device *dev, wddm_retirement &retirement, bool signal)
{
   uint32_t final_count = 0;
   mtx_lock(&dev->bo_mutex);
   for (uint32_t i = 0; i < retirement.bo_count; ++i) {
      auto *bo = container_of(retirement.bos[i].bo, wddm_bo, storage);
      if (unreference_bo_locked(dev, bo))
         retirement.bos[final_count++] = retirement.bos[i];
   }
   mtx_unlock(&dev->bo_mutex);
   for (uint32_t i = 0; i < final_count; ++i)
      destroy_bo(dev, container_of(retirement.bos[i].bo, wddm_bo, storage));
   for (uint32_t i = 0; i < retirement.event_count; ++i) {
      if (signal && !SetEvent(retirement.events[i]))
         vk_device_set_lost(&dev->vk, "WDDM completion event signal failed");
      CloseHandle(retirement.events[i]);
   }
   retirement.bo_count = 0;
   retirement.event_count = 0;
   retirement.ticket = {};
   retirement.serial = 0;
}

static void CALLBACK
retire_submit(PTP_CALLBACK_INSTANCE, void *data, PTP_WORK)
{
   auto *dev = static_cast<tu_device *>(data);
   auto *backend = dev->wddm;
   for (;;) {
      EnterCriticalSection(&backend->ring_lock);
      if (!backend->in_flight) {
         backend->retire_running = false;
         WakeAllConditionVariable(&backend->ring_cv);
         LeaveCriticalSection(&backend->ring_lock);
         return;
      }
      wddm_retirement &slot = backend->slots[backend->tail];
      LeaveCriticalSection(&backend->ring_lock);

      VkResult result = VK_SUCCESS;
      if (slot.ticket.fence) {
         result = tu_wddm_retire(backend->device, slot.ticket, slot.bos.get(), slot.bo_count);
         if (result != VK_SUCCESS)
            vk_device_set_lost(&dev->vk, "WDDM submission retirement failed (%d)", result);
      }
      uint32_t done_serial = slot.serial;
      finish_retirement(dev, slot, result == VK_SUCCESS);
      InterlockedExchange(&backend->completed, done_serial);
      WakeByAddressAll((void *)&backend->completed);

      EnterCriticalSection(&backend->ring_lock);
      backend->tail = (backend->tail + 1) % TU_WDDM_MAX_INFLIGHT;
      --backend->in_flight;
      WakeAllConditionVariable(&backend->ring_cv);
      LeaveCriticalSection(&backend->ring_lock);
   }
}

struct wddm_submit {
   util_dynarray entries;
   bool out_of_memory;
};

static void *
submit_create(tu_device *)
{
   return new (std::nothrow) wddm_submit{};
}

static void
submit_finish(tu_device *, void *data)
{
   auto *submit = static_cast<wddm_submit *>(data);
   util_dynarray_fini(&submit->entries);
   delete submit;
}

static void
submit_add_entries(tu_device *, void *data, tu_cs_entry *entries, unsigned count)
{
   auto *submit = static_cast<wddm_submit *>(data);
   if (!count || submit->out_of_memory)
      return;
   auto *dst = util_dynarray_grow(&submit->entries, tu_cs_entry, count);
   if (dst)
      memcpy(dst, entries, size_t(count) * sizeof(tu_cs_entry));
   else
      submit->out_of_memory = true;
}

/* The previous worker has released every BO and event before the next submit. */
template<typename T>
static bool
reserve_retirement_array(std::unique_ptr<T[]> &array, uint32_t &capacity, uint32_t count)
{
   if (count <= capacity)
      return true;
   std::unique_ptr<T[]> next(new (std::nothrow) T[count]);
   if (!next)
      return false;
   array = std::move(next);
   capacity = count;
   return true;
}

static VkResult
prepare_signal_events(wddm_retirement &retirement, struct vk_sync_signal *signals, uint32_t signal_count)
{
   if (!signal_count)
      return VK_SUCCESS;
   if (!reserve_retirement_array(retirement.events, retirement.event_capacity, signal_count))
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   for (uint32_t i = 0; i < signal_count; ++i) {
      auto *s = static_cast<wddm_sync *>(signals[i].sync);
      if (!DuplicateHandle(GetCurrentProcess(), s->event, GetCurrentProcess(), &retirement.events[i],
                           EVENT_MODIFY_STATE, FALSE, 0))
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      ++retirement.event_count;
      if (!ResetEvent(s->pending) || !ResetEvent(retirement.events[i]))
         return VK_ERROR_DEVICE_LOST;
   }
   return VK_SUCCESS;
}

static VkResult
submit_entries(tu_queue *queue, wddm_submit *submit, wddm_retirement &retirement,
               struct vk_sync_signal *signals, uint32_t signal_count)
{
   tu_device *dev = queue->device;
   auto *backend = dev->wddm;
   VkResult event_result = prepare_signal_events(retirement, signals, signal_count);
   if (event_result != VK_SUCCESS)
      return event_result;
   mtx_lock(&dev->bo_mutex);
   if (!reserve_retirement_array(retirement.bos, retirement.bo_capacity, backend->bo_count)) {
      mtx_unlock(&dev->bo_mutex);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   list_for_each_entry(wddm_bo, bo, &backend->bos, link) {
      tu_bo_get_ref(&bo->base);
      bo->base.submit_bo_list_idx = retirement.bo_count;
      retirement.bos[retirement.bo_count++] = {&bo->storage, bo->writable};
   }
   mtx_unlock(&dev->bo_mutex);

   unsigned count = util_dynarray_num_elements(&submit->entries, tu_cs_entry);
   auto *entries = static_cast<const tu_cs_entry *>(util_dynarray_begin(&submit->entries));
   tu_wddm_ib ibs[TU_WDDM_MAX_IBS];
   while (count) {
      unsigned n = MIN2(count, ARRAY_SIZE(ibs));
      for (unsigned j = 0; j < n; ++j)
         ibs[j] = {entries[j].bo->submit_bo_list_idx, entries[j].offset, entries[j].size};
      tu_wddm_ticket ticket = {};
      VkResult result = tu_wddm_submit(backend->device, retirement.bos.get(), retirement.bo_count, ibs, n,
                                       &ticket, queue->vk.queue_family_index != 0);
      if (result != VK_SUCCESS)
         return result;
      count -= n;
      entries += n;
      if (count) {
         result = tu_wddm_retire(backend->device, ticket, retirement.bos.get(), retirement.bo_count);
         if (result != VK_SUCCESS)
            return result;
      } else {
         retirement.ticket = ticket;
      }
   }
   return VK_SUCCESS;
}

static VkResult
queue_submit(tu_queue *queue, void *data, struct vk_sync_wait *waits, uint32_t wait_count,
             struct vk_sync_signal *signals, uint32_t signal_count, tu_u_trace_submission_data *)
{
   auto *submit = static_cast<wddm_submit *>(data);
   tu_device *dev = queue->device;
   auto *backend = dev->wddm;
   if (submit->out_of_memory)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   bool has_entries = util_dynarray_num_elements(&submit->entries, tu_cs_entry) != 0;
   vk_sync_wait_flags wait_flags = has_entries ? VK_SYNC_WAIT_COMPLETE : VK_SYNC_WAIT_PENDING;
   VkResult result = vk_sync_wait_many(&dev->vk, wait_count, waits, wait_flags, UINT64_MAX);
   if (result != VK_SUCCESS)
      return result;
   if (vk_device_is_lost(&dev->vk))
      return VK_ERROR_DEVICE_LOST;
   if (!has_entries) {
      if (!signal_count) {
         tu_wddm_drain(backend);
         return VK_SUCCESS;
      }
      EnterCriticalSection(&backend->submit_lock);
      EnterCriticalSection(&backend->ring_lock);
      if (!backend->in_flight) {
         LeaveCriticalSection(&backend->ring_lock);
         LeaveCriticalSection(&backend->submit_lock);
         return vk_sync_signal_many(&dev->vk, signal_count, signals);
      }
      while (backend->in_flight >= TU_WDDM_MAX_INFLIGHT)
         SleepConditionVariableCS(&backend->ring_cv, &backend->ring_lock, INFINITE);
      uint32_t idx = backend->head;
      LeaveCriticalSection(&backend->ring_lock);

      wddm_retirement &slot = backend->slots[idx];
      result = prepare_signal_events(slot, signals, signal_count);
      if (result != VK_SUCCESS) {
         finish_retirement(dev, slot, false);
         LeaveCriticalSection(&backend->submit_lock);
         return vk_device_set_lost(&dev->vk, "WDDM signal-only submission failed (%d)", result);
      }
      slot.serial = queue->fence = ++backend->serial;

      EnterCriticalSection(&backend->ring_lock);
      backend->head = (idx + 1) % TU_WDDM_MAX_INFLIGHT;
      ++backend->in_flight;
      bool start_worker = !backend->retire_running;
      if (start_worker)
         backend->retire_running = true;
      LeaveCriticalSection(&backend->ring_lock);

      bool pending = true;
      for (uint32_t i = 0; i < signal_count; ++i)
         if (!SetEvent(static_cast<wddm_sync *>(signals[i].sync)->pending))
            pending = false;
      LeaveCriticalSection(&backend->submit_lock);
      if (start_worker)
         SubmitThreadpoolWork(backend->worker);
      return pending ? VK_SUCCESS : vk_device_set_lost(&dev->vk, "WDDM pending event signal failed");
   }

   EnterCriticalSection(&backend->submit_lock);
   EnterCriticalSection(&backend->ring_lock);
   while (backend->in_flight >= TU_WDDM_MAX_INFLIGHT)
      SleepConditionVariableCS(&backend->ring_cv, &backend->ring_lock, INFINITE);
   uint32_t idx = backend->head;
   LeaveCriticalSection(&backend->ring_lock);

   wddm_retirement &slot = backend->slots[idx];
   result = submit_entries(queue, submit, slot, signals, signal_count);
   if (result != VK_SUCCESS) {
      finish_retirement(dev, slot, false);
      LeaveCriticalSection(&backend->submit_lock);
      return vk_device_set_lost(&dev->vk, "WDDM queue submission failed (%d)", result);
   }
   slot.serial = queue->fence = ++backend->serial;

   EnterCriticalSection(&backend->ring_lock);
   backend->head = (idx + 1) % TU_WDDM_MAX_INFLIGHT;
   ++backend->in_flight;
   bool start_worker = !backend->retire_running;
   if (start_worker)
      backend->retire_running = true;
   LeaveCriticalSection(&backend->ring_lock);

   bool pending = true;
   for (uint32_t i = 0; i < signal_count; ++i)
      if (!SetEvent(static_cast<wddm_sync *>(signals[i].sync)->pending))
         pending = false;
   LeaveCriticalSection(&backend->submit_lock);
   if (start_worker)
      SubmitThreadpoolWork(backend->worker);
   return pending ? VK_SUCCESS : vk_device_set_lost(&dev->vk, "WDDM pending event signal failed");
}

static VkResult
queue_wait_fence(tu_queue *queue, uint32_t fence, uint64_t timeout_ns)
{
   auto *dev = queue->device;
   auto *completed = &dev->wddm->completed;
   uint64_t deadline = os_time_get_absolute_timeout(timeout_ns);
   while (!vk_device_is_lost(&dev->vk)) {
      LONG seen = InterlockedCompareExchange(completed, 0, 0);
      if (int32_t(fence - uint32_t(seen)) <= 0)
         return VK_SUCCESS;
      uint64_t now = os_time_get_nano();
      if (now >= deadline)
         return VK_TIMEOUT;
      DWORD ms = DIV_ROUND_UP(MIN2(deadline - now, UINT64_C(1000000000)), UINT64_C(1000000));
      if (!WaitOnAddress(completed, &seen, sizeof(seen), ms) && GetLastError() != ERROR_TIMEOUT)
         return vk_device_set_lost(&dev->vk, "WDDM queue fence wait failed");
   }
   return VK_ERROR_DEVICE_LOST;
}

static const tu_knl wddm_knl = {
   .name = "wddm",
   .device_init = device_init,
   .device_finish = device_finish,
   .device_get_gpu_timestamp = [](tu_device *, uint64_t *) { return -1; },
   .device_get_suspend_count = [](tu_device *, uint64_t *) { return -1; },
   .device_check_status = device_status,
   .submitqueue_new = [](tu_device *dev, tu_queue *q) {
      return int(tu_wddm_context_create(dev->wddm->device, q->vk.queue_family_index != 0));
   },
   .submitqueue_close = [](tu_device *, tu_queue *) {},
   .bo_init = bo_init,
   .bo_init_dmabuf = [](tu_device *, tu_bo **, uint64_t, uint64_t, tu_bo_alloc_flags, int) {
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   },
   .bo_export_dmabuf = [](tu_device *, tu_bo *) { return -1; },
   .bo_map = [](tu_device *, tu_bo *, void *) { return VK_ERROR_MEMORY_MAP_FAILED; },
   .bo_allow_dump = [](tu_device *, tu_bo *bo) { bo->dump = true; },
   .bo_finish = bo_finish,
   .submit_create = submit_create,
   .submit_finish = submit_finish,
   .submit_add_entries = submit_add_entries,
   .queue_submit = queue_submit,
   .queue_wait_fence = queue_wait_fence,
};

struct adapter_list {
   tu_instance *instance;
   list_head devices;
};

static VkResult
add_adapter(void *data, const tu_wddm_adapter *adapter)
{
   if (adapter->gpu_id != 660)
      return VK_SUCCESS;
   auto *pending = static_cast<adapter_list *>(data);
   auto *instance = pending->instance;
   auto *dev = static_cast<tu_physical_device *>(vk_zalloc(
      &instance->vk.alloc, sizeof(tu_physical_device), 8, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE));
   if (!dev)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   dev->instance = instance;
   dev->local_fd = dev->master_fd = dev->kgsl_dma_fd = -1;
   dev->wddm_luid = adapter->luid;
   dev->dev_id.gpu_id = adapter->gpu_id;
   dev->dev_id.chip_id = adapter->chip_id;
   dev->gmem_base = adapter->gmem_base;
   dev->gmem_size = adapter->gmem_size;
   dev->uche_trap_base = UINT64_C(0x1fffffffff000);
   dev->va_start = adapter->minimum_address;
   dev->va_size = adapter->va_size;
   dev->heap.size = tu_get_system_heap_size(dev);
   dev->heap.flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
   dev->submitqueue_priority_count = 1;
   dev->ubwc_config.highest_bank_bit = adapter->highest_bank_bit;
   dev->ubwc_config.bank_swizzle_levels = ~0u;
   dev->ubwc_config.macrotile_mode = FDL_MACROTILE_INVALID;
   dev->has_cached_coherent_memory = adapter->cached_bos;
   dev->sync_types[0] = &wddm_sync_type;
   dev->timeline_type = vk_sync_timeline_get_type(&wddm_sync_type);
   dev->sync_types[1] = &dev->timeline_type.sync;
   VkResult result = tu_physical_device_init(dev, instance);
   if (result != VK_SUCCESS) {
      vk_free(&instance->vk.alloc, dev);
      return result;
   }
   /* Both WDDM contexts submit to the same general-purpose CP. VidSch
    * accounts compute separately while the existing worker retires in order. */
   if (adapter->compute_node) {
      static const VkQueueFamilyProperties compute = {
         VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 1, 48, {1, 1, 1}
      };
      assert(dev->num_queue_families == 1 && !dev->has_sparse);
      dev->queue_families[dev->num_queue_families++] = {TU_QUEUE_GFX, &compute};
   }
   auto &ext = dev->vk.supported_extensions;
   ext.KHR_external_fence_fd = false;
   ext.KHR_external_memory_fd = false;
   ext.KHR_external_semaphore_fd = false;
   ext.EXT_external_memory_dma_buf = false;
   ext.EXT_image_drm_format_modifier = false;
   ext.EXT_physical_device_drm = false;
   ext.EXT_map_memory_placed = false;
   ext.KHR_calibrated_timestamps = false;
   ext.EXT_calibrated_timestamps = false;
   dev->vk.supported_features.memoryMapPlaced = false;
   dev->vk.supported_features.memoryUnmapReserve = false;
   auto &props = dev->vk.properties;
   memcpy(props.deviceLUID, &adapter->luid, VK_LUID_SIZE);
   props.deviceLUIDValid = true;
   props.deviceNodeMask = 1;
   props.maxMemoryAllocationSize = TU_WDDM_MAX_BO_SIZE;
   props.maxBufferSize = TU_WDDM_MAX_BO_SIZE;
   props.maxMemoryAllocationCount = adapter->max_bos;
   dev->emulate_second_queue = -1;
   list_addtail(&dev->vk.link, &pending->devices);
   return VK_SUCCESS;
}

VkResult
tu_knl_wddm_enumerate(tu_instance *instance)
{
   instance->knl = &wddm_knl;
   adapter_list pending = {instance};
   list_inithead(&pending.devices);
   VkResult result = tu_wddm_enumerate_adapters(&pending, add_adapter);
   if (result == VK_SUCCESS) {
      list_splicetail(&pending.devices, &instance->vk.physical_devices.list);
   } else {
      list_for_each_entry_safe(vk_physical_device, dev, &pending.devices, link) {
         list_del(&dev->link);
         instance->vk.physical_devices.destroy(dev);
      }
   }
   return result;
}
