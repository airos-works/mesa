/*
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _APPLE_AGX_HAIKU_H
#define _APPLE_AGX_HAIKU_H


/*	The interface of the M1's GPU driver (apple_agx) to user land: Linux's
	asahi UAPI (asahi_drm.h, the one in mainline Linux since 6.16) and the
	generic DRM requests Mesa's asahi driver uses (drm.h), with their
	structures unchanged, behind Haiku ioctl op codes APPLE_AGX_HAIKU_OP(nr),
	nr being the Linux DRM ioctl number: the driver's own requests are
	0x40-0x4a (DRM_COMMAND_BASE + DRM_ASAHI_*), the generic ones keep their
	numbers. The length argument of ioctl() is the size of the structure the
	request names (IOCPARM_LEN() of the Linux request code); that many bytes
	are copied in, zero-extended to the driver's structure, and copied back
	out, as drm_ioctl() does. Haiku-only requests use nr 0xe0-0xef.

	The same scheme as the Adreno driver's (adreno_haiku.h); Mesa's stand-in
	for libdrm sends
		ioctl(fd, APPLE_AGX_HAIKU_OP(request & 0xff), arg, IOCPARM_LEN(request))

	Differences from Linux, all where Haiku has no equivalent:
	- No mmap(): APPLE_AGX_HAIKU_NR_MAP_BO clones a buffer into the caller,
	  and DRM_ASAHI_GEM_MMAP_OFFSET returns 0.
	- Buffers, sync objects and sync files as file descriptors (PRIME,
	  ABI 3) are descriptors the driver makes itself, without a path (as
	  Linux' anonymous files): see "Object file descriptors" below.
	- Buffers are physically contiguous (the GPU's pages are 16 KiB, the
	  CPU's 4 KiB); a buffer's size is rounded up to 16 KiB.
	- User time stamps (drm_asahi_timestamps, for timer queries) are not
	  written: their handles are ignored.
	- APPLE_AGX_HAIKU_NR_FRAME_BUFFER hands out the boot frame buffer (the
	  one the app_server draws on) as a buffer object, so that a frame can
	  be copied into the screen by the GPU (direct presentation).
	- A team that dies or closes the device has its jobs finished by the
	  GPU, then everything of it taken down (VMs, queues, buffers, sync
	  objects).

	The device is published only when the driver is switched on (the
	driver's settings, "enable true") and the GPU's firmware runs; a
	crashed firmware makes every request fail with ENODEV, so that OpenGL
	falls back to software at the next start. */


#include <SupportDefs.h>


#define APPLE_AGX_HAIKU_DEVICE_PATH			"/dev/graphics/apple_agx/0"
#define APPLE_AGX_HAIKU_DEVICE_ENV			"HAIKU_AGX_DEVICE"

// 'A' 'G' 'X' nn
#define APPLE_AGX_HAIKU_OP_BASE				0x41475800u
#define APPLE_AGX_HAIKU_OP(nr)				(APPLE_AGX_HAIKU_OP_BASE | ((nr) & 0xffu))
#define APPLE_AGX_HAIKU_OP_NR(op)			((op) & 0xffu)
#define APPLE_AGX_HAIKU_IS_OP(op)			(((op) & 0xffffff00u) == APPLE_AGX_HAIKU_OP_BASE)

// generic DRM ioctls the driver answers (drm.h numbers and structures)
#define APPLE_AGX_HAIKU_NR_VERSION				0x00	// struct drm_version
#define APPLE_AGX_HAIKU_NR_GEM_CLOSE			0x09	// struct drm_gem_close
#define APPLE_AGX_HAIKU_NR_GET_CAP				0x0c	// struct drm_get_cap
#define APPLE_AGX_HAIKU_NR_PRIME_HANDLE_TO_FD	0x2d	// struct drm_prime_handle
#define APPLE_AGX_HAIKU_NR_PRIME_FD_TO_HANDLE	0x2e	// (ABI 3)
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_CREATE		0xbf
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_DESTROY		0xc0
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_HANDLE_TO_FD	0xc1	// struct drm_syncobj_handle
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_FD_TO_HANDLE	0xc2	// (ABI 3)
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_WAIT			0xc3
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_RESET		0xc4
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_SIGNAL		0xc5
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_TIMELINE_WAIT 0xca
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_QUERY		0xcb
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_TRANSFER		0xcc
#define APPLE_AGX_HAIKU_NR_SYNCOBJ_TIMELINE_SIGNAL 0xcd

// the driver's own (asahi_drm.h: DRM_COMMAND_BASE 0x40 + DRM_ASAHI_*)
#define APPLE_AGX_HAIKU_NR_ASAHI_FIRST			0x40	// DRM_ASAHI_GET_PARAMS
#define APPLE_AGX_HAIKU_NR_ASAHI_LAST			0x4a	// DRM_ASAHI_SUBMIT

// Haiku-only
#define APPLE_AGX_HAIKU_NR_MAP_BO		0xe0	// struct apple_agx_haiku_map_bo
#define APPLE_AGX_HAIKU_NR_STATS		0xe1	// struct apple_agx_haiku_stats
#define APPLE_AGX_HAIKU_NR_FRAME_BUFFER	0xe2	// struct apple_agx_haiku_frame_buffer

#define APPLE_AGX_HAIKU_ABI_VERSION		3


/*	Object file descriptors (ABI 3). DRM_IOCTL_PRIME_HANDLE_TO_FD (flags
	O_CLOEXEC and O_RDWR or O_RDONLY: DRM_CLOEXEC, DRM_RDWR) gives a buffer's
	file descriptor (a dma-buf's), DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD a sync
	object's, or with DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE a sync
	file of its current fence (of "point" with ..._FLAGS_TIMELINE). They are
	descriptors of the caller's team like any other: dup(), fork() and a
	unix socket (SCM_RIGHTS) hand them on, close() lets go of them. The
	FD_TO_HANDLE requests take them back in any open of the device (the
	same handle for a buffer the open has already), from the caller's own
	descriptor table only: a team that does not hold the descriptor cannot
	name what it stands for. DRM_IOCTL_GET_CAP's DRM_CAP_PRIME says that the
	driver has them (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT).

	Not buffers of a VM (DRM_ASAHI_GEM_VM_PRIVATE) and not the frame buffer
	(EINVAL). A buffer's memory is freed once no open, descriptor or mapping
	holds it and every job that could use it is done.

	A buffer's descriptor: lseek(fd, 0, SEEK_END) is its size, fstat()'s
	st_ino names the buffer; Linux' dma-buf.h requests
	DMA_BUF_IOCTL_EXPORT_SYNC_FILE and DMA_BUF_IOCTL_IMPORT_SYNC_FILE take
	fences out of and into its reservation (implicit synchronization, which
	the driver leaves to user land: it adds no fences of its own);
	poll()'s POLLIN means no writer is pending, POLLOUT nothing at all.
	A sync file's: poll()'s POLLIN means signaled; Linux' sync_file.h
	requests SYNC_IOC_MERGE and SYNC_IOC_FILE_INFO. Their op codes are
	matched by type and number only (APPLE_AGX_HAIKU_IOC_GROUP() and
	APPLE_AGX_HAIKU_IOC_NR()), so that Linux' and BSD's encodings of the
	direction both work; the structures are Linux', below. A sync
	object's descriptor answers nothing but being imported. */

#define APPLE_AGX_HAIKU_IOC_GROUP(op)		(((op) >> 8) & 0xffu)
#define APPLE_AGX_HAIKU_IOC_NR(op)			((op) & 0xffu)

#define APPLE_AGX_HAIKU_DMA_BUF_GROUP		'b'		// dma-buf.h
#define APPLE_AGX_HAIKU_DMA_BUF_SYNC		0		// no-op: memory is coherent
#define APPLE_AGX_HAIKU_DMA_BUF_SET_NAME	1		// no-op
#define APPLE_AGX_HAIKU_DMA_BUF_EXPORT_SYNC_FILE 2
#define APPLE_AGX_HAIKU_DMA_BUF_IMPORT_SYNC_FILE 3

#define APPLE_AGX_HAIKU_SYNC_FILE_GROUP		'>'		// sync_file.h
#define APPLE_AGX_HAIKU_SYNC_MERGE			3
#define APPLE_AGX_HAIKU_SYNC_FILE_INFO		4

#define APPLE_AGX_HAIKU_DMA_BUF_SYNC_READ	(1 << 0)
#define APPLE_AGX_HAIKU_DMA_BUF_SYNC_WRITE	(2 << 0)

// struct dma_buf_export_sync_file, struct dma_buf_import_sync_file
struct apple_agx_haiku_dma_buf_sync_file {
	uint32	flags;					// DMA_BUF_SYNC_READ, _WRITE
	int32	fd;						// out (export), in (import)
};

// struct sync_merge_data
struct apple_agx_haiku_sync_merge {
	char	name[32];
	int32	fd2;
	int32	fence;					// out
	uint32	flags;
	uint32	pad;
};

// struct sync_fence_info
struct apple_agx_haiku_sync_fence_info {
	char	obj_name[32];
	char	driver_name[32];
	int32	status;					// 1 signaled, 0 pending, < 0 failed
	uint32	flags;
	uint64	timestamp_ns;
};

// struct sync_file_info
struct apple_agx_haiku_sync_file_info {
	char	name[32];
	int32	status;
	uint32	flags;
	uint32	num_fences;				// in: entries at sync_fence_info (0:
	uint32	pad;					// only the count); out: the count
	uint64	sync_fence_info;
};


/*	APPLE_AGX_HAIKU_OP(APPLE_AGX_HAIKU_NR_MAP_BO) replaces
	GEM_MMAP_OFFSET + mmap(): the buffer's kernel area is cloned into the
	calling team, cached (the GPU is coherent with the CPU's caches). With
	address 0 the clone goes anywhere, otherwise exactly there. Unmap with
	delete_area(area). */
struct apple_agx_haiku_map_bo {
	uint32	handle;					// in: buffer handle
	int32	area;					// out: the clone's area
	uint64	address;				// in: placement or 0; out: address
	uint64	size;					// out
	uint32	flags;					// in: none yet
	uint32	reserved;
};

/*	APPLE_AGX_HAIKU_OP(APPLE_AGX_HAIKU_NR_FRAME_BUFFER) (ABI 2): a handle of
	the calling file for the boot frame buffer (the boot loader's, which the
	app_server draws on through the "framebuffer" driver), to be bound into
	a VM like any buffer and written by the GPU. The buffer starts at the
	16 KiB page the frame buffer starts in and ends at the 16 KiB page it
	ends in; the first pixel is at "offset". Its memory is never freed and
	it cannot be mapped (MAP_BO fails): the CPU writes the frame buffer
	through the framebuffer driver's clone. "depth" is the boot frame
	buffer's: 30 is B_RGB30 (10 bits each of red, green and blue from bit
	0 up), 32 B_RGB32. ENODEV: no frame buffer. */
struct apple_agx_haiku_frame_buffer {
	uint32	flags;					// in: none yet
	uint32	handle;					// out: buffer handle
	uint64	size;					// out: the buffer's size
	uint64	offset;					// out: the first pixel's
	uint64	physical;				// out: the frame buffer's address
	uint32	width;					// out: pixels
	uint32	height;					// out: rows
	uint32	bytes_per_row;			// out
	uint32	depth;					// out: bits per pixel (30, 32, ...)
	uint32	reserved[4];
};

/*	APPLE_AGX_HAIKU_OP(APPLE_AGX_HAIKU_NR_STATS): what the driver holds, for
	tests (leaks after a team's end) and the lab's tools. */
struct apple_agx_haiku_stats {
	uint32	files;					// open files
	uint32	vms;
	uint32	queues;
	uint32	buffers;				// buffer objects of all files
	uint64	buffer_bytes;
	uint32	syncobjs;
	uint32	jobs_in_flight;
	uint64	jobs_submitted;			// since the start
	uint64	jobs_completed;
	uint32	gpu_objects;			// the firmware's objects (kernel half)
	uint32	uat_tables;				// page table pages in use
	uint32	faults;					// GPU faults and timeouts seen
	uint32	tvb_grows;				// tiler heaps grown before a render
	uint64	deferred_bytes;			// buffer memory waiting for jobs
	uint32	vm_slots;				// TTB slots bound
	uint32	frame_buffers;			// frame buffer handles (ABI 2)
	uint32	object_fds;				// object file descriptors alive (ABI 3)
	uint32	shared_buffers;			// buffers exported or imported (ABI 3)
	uint32	reserved[4];
};


#endif	// _APPLE_AGX_HAIKU_H
