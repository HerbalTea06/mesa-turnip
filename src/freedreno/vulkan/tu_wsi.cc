/*
 * Copyright © 2016 Red Hat
 * SPDX-License-Identifier: MIT
 *
 * based on intel anv code:
 * Copyright © 2015 Intel Corporation
 */

#include "tu_wsi.h"

#include "drm-uapi/drm_fourcc.h"

#include "vk_util.h"
#include "wsi_common_drm.h"

#include "tu_device.h"

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
tu_wsi_proc_addr(VkPhysicalDevice physicalDevice, const char *pName)
{
   VK_FROM_HANDLE(tu_physical_device, pdevice, physicalDevice);
   return vk_instance_get_proc_addr_unchecked(&pdevice->instance->vk, pName);
}

static bool
tu_wsi_can_present_on_device(VkPhysicalDevice physicalDevice, int fd)
{
#ifdef HAVE_LIBDRM
   VK_FROM_HANDLE(tu_physical_device, pdevice, physicalDevice);
   return wsi_common_drm_devices_equal(fd, pdevice->local_fd);
#else
   return true;
#endif
}

VkResult
tu_wsi_init(struct tu_physical_device *physical_device)
{
   VkResult result;

   struct wsi_device_options options = {};
#ifdef VK_USE_PLATFORM_WIN32_KHR
   options.sw_device = true;

   struct vk_device_extension_table *ext = &physical_device->vk.supported_extensions;
   ext->KHR_present_id = false;
   ext->KHR_present_id2 = false;
   ext->KHR_present_wait = false;
   ext->KHR_present_wait2 = false;
   ext->EXT_present_timing = false;
   ext->GOOGLE_display_timing = false;

   struct vk_features *features = &physical_device->vk.supported_features;
   features->presentId = false;
   features->presentId2 = false;
   features->presentWait = false;
   features->presentWait2 = false;
   features->presentTiming = false;
   features->presentAtRelativeTime = false;
   features->presentAtAbsoluteTime = false;
#endif
   result = wsi_device_init(&physical_device->wsi_device,
                            tu_physical_device_to_handle(physical_device),
                            tu_wsi_proc_addr,
                            &physical_device->instance->vk.alloc,
                            physical_device->master_fd,
                            &physical_device->instance->drirc.options,
                            &options);
   if (result != VK_SUCCESS)
      return result;

   physical_device->wsi_device.supports_modifiers = !options.sw_device;
   physical_device->wsi_device.can_present_on_device =
      tu_wsi_can_present_on_device;
#if defined(VK_USE_PLATFORM_WIN32_KHR) && defined(TU_HAS_WDDM)
   physical_device->wsi_device.wants_linear = true;
#endif

   physical_device->vk.wsi_device = &physical_device->wsi_device;

   return VK_SUCCESS;
}

void
tu_wsi_finish(struct tu_physical_device *physical_device)
{
   physical_device->vk.wsi_device = NULL;
   wsi_device_finish(&physical_device->wsi_device,
                     &physical_device->instance->vk.alloc);
}
