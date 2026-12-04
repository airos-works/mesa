/*
 * Copyright 2026, air/OS. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

/* air/OS (Haiku): the part of libdrm that Mesa's asahi driver uses, on top
 * of the native "apple_agx" kernel driver of Apple's M1
 * (/dev/graphics/apple_agx/0). Made from the Adreno driver's stand-in
 * (tools/dragon-q8b/mesa/xf86drm.h in the air/OS tree).
 *
 * The kernel takes Linux's drm.h and asahi_drm.h structures unchanged. Its
 * contract is headers/private/graphics/apple_agx/apple_agx_haiku.h in the
 * air/OS tree: a request goes out as op code APPLE_AGX_HAIKU_OP(nr), nr
 * being the Linux DRM ioctl number (the request's low 8 bits), with the
 * length of the structure the request encodes (IOCPARM_LEN). So this needs
 * no table.
 *
 * Semantics follow libdrm 2.4.123, with these differences:
 *  - drmIoctl() returns -1 with errno set, as libdrm does; the sync object
 *    functions return 0 or -errno like libdrm's, so a timed out wait gives
 *    -ETIME (which is positive on Haiku: callers compare with -ETIME or 0,
 *    never with "< 0");
 *  - a sync object wait that runs out of time fails with ETIME whatever the
 *    kernel used, and is not retried on EAGAIN.
 * Sync object wait timeouts are absolute CLOCK_MONOTONIC nanoseconds, as on
 * Linux (on Haiku that is system_time() * 1000); INT64_MAX waits for good.
 *
 * Buffers, sync objects and sync files as file descriptors (PRIME, ABI 3
 * of apple_agx_haiku.h) are descriptors apple_agx makes itself: they pass
 * between processes as any other (SCM_RIGHTS) and are imported from the
 * caller's own table. A buffer's descriptor answers lseek(SEEK_END) with
 * its size and dma-buf.h's EXPORT/IMPORT_SYNC_FILE, a sync file poll() and
 * sync_file.h's requests: those requests (anything that is not DRM's, type
 * 'd') go to the descriptor as they are. The PRIME and syncobj descriptor
 * functions return 0 or -1 with errno set, as libdrm's do. A kernel before
 * ABI 3 does not answer DRM_CAP_PRIME (haiku_agx_has_prime()).
 */
#ifndef __HAIKU__
/* everywhere else (the host tools' build, for one): the real libdrm */
#include_next <xf86drm.h>
#else

#ifndef HAIKU_AGX_XF86DRM_H
#define HAIKU_AGX_XF86DRM_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include "drm-uapi/drm.h"
#include "drm-uapi/asahi_drm.h"

/* from the air/OS tree, by path (the build adds its directory) */
#include <apple_agx_haiku.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DRM_CLOEXEC O_CLOEXEC
#define DRM_RDWR O_RDWR

typedef struct _drmVersion {
   int version_major;
   int version_minor;
   int version_patchlevel;
   int name_len;
   char *name;
   int date_len;
   char *date;
   int desc_len;
   char *desc;
} drmVersion, *drmVersionPtr;

static inline int
drmIoctl(int fd, unsigned long request, void *arg)
{
   /* dma-buf.h's and sync_file.h's requests go to buffer and sync file
    * descriptors unchanged (apple_agx matches their type and number) */
   unsigned long op = ((request >> 8) & 0xff) == DRM_IOCTL_BASE
      ? APPLE_AGX_HAIKU_OP(request & 0xff) : request;
   int ret = ioctl(fd, op, arg, (size_t)IOCPARM_LEN(request));
   return ret < 0 ? -1 : 0;
}

static inline void
drmFreeVersion(drmVersionPtr version)
{
   if (version == NULL)
      return;
   free(version->name);
   free(version->date);
   free(version->desc);
   free(version);
}

static inline drmVersionPtr
drmGetVersion(int fd)
{
   struct drm_version request;
   memset(&request, 0, sizeof(request));
   if (drmIoctl(fd, DRM_IOCTL_VERSION, &request) != 0)
      return NULL;
   drmVersionPtr version = (drmVersionPtr)calloc(1, sizeof(*version));
   if (version == NULL)
      return NULL;
   version->name = (char *)calloc(1, request.name_len + 1);
   version->date = (char *)calloc(1, request.date_len + 1);
   version->desc = (char *)calloc(1, request.desc_len + 1);
   if (version->name == NULL || version->date == NULL
       || version->desc == NULL) {
      drmFreeVersion(version);
      return NULL;
   }
   request.name = version->name;
   request.date = version->date;
   request.desc = version->desc;
   if (drmIoctl(fd, DRM_IOCTL_VERSION, &request) != 0) {
      drmFreeVersion(version);
      return NULL;
   }
   version->version_major = request.version_major;
   version->version_minor = request.version_minor;
   version->version_patchlevel = request.version_patchlevel;
   version->name_len = request.name_len;
   version->date_len = request.date_len;
   version->desc_len = request.desc_len;
   return version;
}

static inline int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   struct drm_syncobj_create args;
   memset(&args, 0, sizeof(args));
   args.flags = flags;
   if (drmIoctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &args) != 0)
      return -errno;
   *handle = args.handle;
   return 0;
}

static inline int
drmSyncobjDestroy(int fd, uint32_t handle)
{
   struct drm_syncobj_destroy args;
   memset(&args, 0, sizeof(args));
   args.handle = handle;
   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &args) != 0 ? -errno : 0;
}

static inline int
haiku_agx_wait_result(void)
{
   if (errno == B_TIMED_OUT || errno == B_WOULD_BLOCK || errno == ETIME)
      return -ETIME;
   return -errno;
}

/* timeout_nsec is absolute (CLOCK_MONOTONIC), as in libdrm */
static inline int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles,
               int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   struct drm_syncobj_wait args;
   memset(&args, 0, sizeof(args));
   args.handles = (uint64_t)(uintptr_t)handles;
   args.timeout_nsec = timeout_nsec;
   args.count_handles = num_handles;
   args.flags = flags;
   if (drmIoctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &args) != 0)
      return haiku_agx_wait_result();
   if (first_signaled)
      *first_signaled = args.first_signaled;
   return 0;
}

static inline int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points,
                       unsigned num_handles, int64_t timeout_nsec,
                       unsigned flags, uint32_t *first_signaled)
{
   struct drm_syncobj_timeline_wait args;
   memset(&args, 0, sizeof(args));
   args.handles = (uint64_t)(uintptr_t)handles;
   args.points = (uint64_t)(uintptr_t)points;
   args.timeout_nsec = timeout_nsec;
   args.count_handles = num_handles;
   args.flags = flags;
   if (drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &args) != 0)
      return haiku_agx_wait_result();
   if (first_signaled)
      *first_signaled = args.first_signaled;
   return 0;
}

static inline int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
   struct drm_syncobj_array args;
   memset(&args, 0, sizeof(args));
   args.handles = (uint64_t)(uintptr_t)handles;
   args.count_handles = handle_count;
   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &args) != 0 ? -errno : 0;
}

static inline int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
   struct drm_syncobj_array args;
   memset(&args, 0, sizeof(args));
   args.handles = (uint64_t)(uintptr_t)handles;
   args.count_handles = handle_count;
   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &args) != 0 ? -errno : 0;
}

static inline int
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points,
                         uint32_t handle_count)
{
   struct drm_syncobj_timeline_array args;
   memset(&args, 0, sizeof(args));
   args.handles = (uint64_t)(uintptr_t)handles;
   args.points = (uint64_t)(uintptr_t)points;
   args.count_handles = handle_count;
   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &args) != 0
      ? -errno : 0;
}

static inline int
drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points,
                uint32_t handle_count)
{
   struct drm_syncobj_timeline_array args;
   memset(&args, 0, sizeof(args));
   args.handles = (uint64_t)(uintptr_t)handles;
   args.points = (uint64_t)(uintptr_t)points;
   args.count_handles = handle_count;
   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &args) != 0 ? -errno : 0;
}

static inline int
drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points,
                 uint32_t handle_count, uint32_t flags)
{
   struct drm_syncobj_timeline_array args;
   memset(&args, 0, sizeof(args));
   args.handles = (uint64_t)(uintptr_t)handles;
   args.points = (uint64_t)(uintptr_t)points;
   args.count_handles = handle_count;
   args.flags = flags;
   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &args) != 0 ? -errno : 0;
}

static inline int
drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point,
                   uint32_t src_handle, uint64_t src_point, uint32_t flags)
{
   struct drm_syncobj_transfer args;
   memset(&args, 0, sizeof(args));
   args.src_handle = src_handle;
   args.dst_handle = dst_handle;
   args.src_point = src_point;
   args.dst_point = dst_point;
   args.flags = flags;
   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &args) != 0 ? -errno : 0;
}

/* Sync objects and buffers as file descriptors (ABI 3): libdrm's */
static inline int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
   struct drm_syncobj_handle args;
   memset(&args, 0, sizeof(args));
   args.handle = handle;
   args.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
   args.fd = -1;
   int ret = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &args);
   if (ret)
      return ret;
   *sync_file_fd = args.fd;
   return 0;
}

static inline int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
   struct drm_syncobj_handle args;
   memset(&args, 0, sizeof(args));
   args.handle = handle;
   args.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
   args.fd = sync_file_fd;
   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &args);
}

static inline int
drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
   struct drm_syncobj_handle args;
   memset(&args, 0, sizeof(args));
   args.fd = obj_fd;
   int ret = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &args);
   if (ret)
      return ret;
   *handle = args.handle;
   return 0;
}

static inline int
drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
   struct drm_syncobj_handle args;
   memset(&args, 0, sizeof(args));
   args.handle = handle;
   args.fd = -1;
   int ret = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &args);
   if (ret)
      return ret;
   *obj_fd = args.fd;
   return 0;
}

static inline int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
   struct drm_prime_handle args;
   memset(&args, 0, sizeof(args));
   args.fd = prime_fd;
   int ret = drmIoctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &args);
   if (ret)
      return ret;
   *handle = args.handle;
   return 0;
}

static inline int
drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
   struct drm_prime_handle args;
   memset(&args, 0, sizeof(args));
   args.handle = handle;
   args.flags = flags;
   args.fd = -1;
   int ret = drmIoctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &args);
   if (ret)
      return ret;
   *prime_fd = args.fd;
   return 0;
}

/* DRM_IOCTL_GET_CAP: apple_agx answers DRM_CAP_SYNCOBJ and
 * DRM_CAP_SYNCOBJ_TIMELINE (1), DRM_CAP_PRIME (import and export, ABI 3),
 * EINVAL for the others */
static inline int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
   struct drm_get_cap cap;
   memset(&cap, 0, sizeof(cap));
   cap.capability = capability;
   int ret = drmIoctl(fd, DRM_IOCTL_GET_CAP, &cap);
   if (ret != 0)
      return -errno;
   *value = cap.value;
   return 0;
}

/* whether the kernel driver has buffers and sync objects as file
 * descriptors (ABI 3) */
static inline bool
haiku_agx_has_prime(int fd)
{
   uint64_t value = 0;
   return drmGetCap(fd, DRM_CAP_PRIME, &value) == 0
      && (value & (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT))
         == (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT);
}

/* Devices (the Vulkan driver finds its GPU through these): one platform
 * device with one render node, apple_agx's device, when it opens and its
 * driver answers DRM_IOCTL_VERSION as "asahi"; none otherwise. */
#define DRM_NODE_PRIMARY 0
#define DRM_NODE_CONTROL 1
#define DRM_NODE_RENDER 2
#define DRM_NODE_MAX 3

#define DRM_BUS_PCI 0
#define DRM_BUS_USB 1
#define DRM_BUS_PLATFORM 2
#define DRM_BUS_HOST1X 3

#define DRM_PLATFORM_DEVICE_NAME_LEN 512

#define HAIKU_AGX_DEVICE_PATH "/dev/graphics/apple_agx/0"

typedef struct _drmPlatformBusInfo {
   char fullname[DRM_PLATFORM_DEVICE_NAME_LEN];
} drmPlatformBusInfo, *drmPlatformBusInfoPtr;

typedef struct _drmPlatformDeviceInfo {
   char **compatible;
} drmPlatformDeviceInfo, *drmPlatformDeviceInfoPtr;

typedef struct _drmDevice {
   char **nodes;
   int available_nodes;
   int bustype;
   union {
      drmPlatformBusInfoPtr platform;
   } businfo;
   union {
      drmPlatformDeviceInfoPtr platform;
   } deviceinfo;
} drmDevice, *drmDevicePtr;

static inline void
drmFreeDevice(drmDevicePtr *device)
{
   if (device == NULL || *device == NULL)
      return;
   free(*device);
   *device = NULL;
}

static inline void
drmFreeDevices(drmDevicePtr devices[], int count)
{
   for (int i = 0; i < count; i++)
      drmFreeDevice(&devices[i]);
}

/* one allocation: the device, its node table, its bus information and the
 * node's path */
static inline drmDevicePtr
haiku_agx_make_device(void)
{
   struct {
      drmDevice device;
      char *nodes[DRM_NODE_MAX];
      drmPlatformBusInfo bus;
      drmPlatformDeviceInfo info;
      char *compatible[2];
      char path[sizeof(HAIKU_AGX_DEVICE_PATH)];
   } *all = (__typeof__(all))calloc(1, sizeof(*all));
   if (all == NULL)
      return NULL;
   strcpy(all->path, HAIKU_AGX_DEVICE_PATH);
   strcpy(all->bus.fullname, "/soc/gpu");
   all->compatible[0] = (char *)"apple,agx-t8103";
   all->info.compatible = all->compatible;
   all->nodes[DRM_NODE_RENDER] = all->path;
   all->device.nodes = all->nodes;
   all->device.available_nodes = 1 << DRM_NODE_RENDER;
   all->device.bustype = DRM_BUS_PLATFORM;
   all->device.businfo.platform = &all->bus;
   all->device.deviceinfo.platform = &all->info;
   return &all->device;
}

static inline bool
haiku_agx_device_answers(void)
{
   int fd = open(HAIKU_AGX_DEVICE_PATH, O_RDWR | O_CLOEXEC);
   if (fd < 0)
      return false;
   drmVersionPtr version = drmGetVersion(fd);
   bool asahi = version != NULL && strcmp(version->name, "asahi") == 0;
   drmFreeVersion(version);
   close(fd);
   return asahi;
}

static inline int
drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
   (void)flags;
   if (!haiku_agx_device_answers())
      return 0;
   if (devices == NULL || max_devices < 1)
      return 1;
   devices[0] = haiku_agx_make_device();
   return devices[0] != NULL ? 1 : -ENOMEM;
}

static inline int
drmGetDevices(drmDevicePtr devices[], int max_devices)
{
   return drmGetDevices2(0, devices, max_devices);
}

/* the device of a render node's device number, as stat() gives it for
 * HAIKU_AGX_DEVICE_PATH: there is only the one */
static inline int
drmGetDeviceFromDevId(dev_t device_id, uint32_t flags, drmDevicePtr *device)
{
   (void)device_id; (void)flags;
   *device = haiku_agx_make_device();
   return *device != NULL ? 0 : -ENOMEM;
}

static inline int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
   (void)fd;
   return drmGetDeviceFromDevId(0, flags, device);
}

static inline int
drmGetDevice(int fd, drmDevicePtr *device)
{
   return drmGetDevice2(fd, 0, device);
}

static inline int
drmGetNodeTypeFromFd(int fd)
{
   (void)fd;
   return DRM_NODE_RENDER;
}

/* APPLE_AGX_HAIKU_NR_MAP_BO: the buffer cloned into this team, at
 * fixed_address if it is not NULL. Unmapped with delete_area(). */
static inline void *
haiku_agx_map_bo(int fd, uint32_t handle, void *fixed_address)
{
   struct apple_agx_haiku_map_bo args;
   memset(&args, 0, sizeof(args));
   args.handle = handle;
   args.address = (uint64_t)(uintptr_t)fixed_address;
   if (ioctl(fd, APPLE_AGX_HAIKU_OP(APPLE_AGX_HAIKU_NR_MAP_BO), &args,
             sizeof(args)) < 0)
      return NULL;
   return (void *)(uintptr_t)args.address;
}

static inline void
haiku_agx_unmap_bo(void *address)
{
   area_id area = area_for(address);
   if (area >= 0)
      delete_area(area);
}

#ifdef __cplusplus
}
#endif

#endif /* HAIKU_AGX_XF86DRM_H */
#endif /* __HAIKU__ */
