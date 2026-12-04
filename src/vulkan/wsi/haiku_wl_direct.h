/*
 * Copyright 2026, air/OS. Distributed under the terms of the MIT License.
 *
 * Between the in-process Wayland server (wayland-server-inproc.so) and a
 * client's Vulkan driver (Mesa's Wayland WSI), for putting a window's frames
 * straight into the screen with the GPU: the Vulkan counterpart of the
 * BGLView interface (haiku_glview_present.h in libglvnd and Mesa).
 *
 * The server knows where a surface's window is on the screen and what of it
 * can be seen (its toplevel is a BDirectWindow); the driver has the frame. At
 * each present the driver asks where the frame may go, has the GPU copy it
 * there, and says what it did. The window is held where it is from the
 * question to the answer, and the server does not let the window system move
 * it again until the GPU has finished the copies (completed()). A commit of a
 * frame that went into the screen is not drawn again by the server: its
 * buffer is only drawn when the window system asks (an uncovered window).
 *
 * The server exports haiku_wl_direct_api(); the driver finds it with
 * dlopen("wayland-server-inproc.so") and dlsym(). The same file is in the
 * server (airos-works/wayland-server) and in Mesa (src/vulkan/wsi); keep the
 * two alike.
 */
#ifndef HAIKU_WL_DIRECT_H
#define HAIKU_WL_DIRECT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAIKU_WL_DIRECT_API_VERSION 1
#define HAIKU_WL_DIRECT_MAX_RECTS 64

/* Where a frame goes, in frame buffer pixels (as haiku_glview_target). */
struct haiku_wl_direct_target {
	/* the frame's top left */
	int32_t origin_x, origin_y;
	/* the size it covers on the screen: larger than the frame on a desktop
	 * drawn at a higher density, where it is enlarged on the way, filtered
	 * unless the scale is a whole number */
	uint32_t dest_width, dest_height;
	uint32_t filter;
	/* the frame buffer's row length, to recognise it */
	uint32_t front_bytes_per_row;
	/* the visible parts: left, top, right, bottom each, both edges
	 * included, within the frame's place */
	uint32_t rect_count;
	int32_t rects[HAIKU_WL_DIRECT_MAX_RECTS * 4];
};

/* Frame buffer formats besides B_RGB32 and B_RGBA32 a driver can present
 * into (attach()). */
enum {
	/* B_RGB30: 10 bits each of blue, green and red from bit 0 */
	HAIKU_WL_DIRECT_FORMAT_RGB30 = 1 << 0,
};

/* What a present did, for presented(). */
enum {
	HAIKU_WL_DIRECT_NOT_PRESENTED = 0,
	/* the copies are on the GPU; completed() follows once they are done */
	HAIKU_WL_DIRECT_PRESENTED_ASYNC = 1,
};

struct haiku_wl_direct_api {
	uint32_t version;

	/* The surface with object ID surface_id of the client whose display
	 * (libwayland-client's struct wl_display) is display, for presents into
	 * the screen: a handle, or NULL where its frames cannot go there (not a
	 * toplevel's surface, its window is not a direct one, or the server
	 * does not know it yet: ask again later). formats are the
	 * HAIKU_WL_DIRECT_FORMAT_* the driver can write. */
	void *(*attach)(void *display, uint32_t surface_id, uint32_t formats);
	/* The handle is not used any more. */
	void (*detach)(void *handle);

	/* At a present of a width x height frame: whether it can go into the
	 * screen, and where. True holds the window where it is until
	 * presented(). The frame must be the size of the surface's last
	 * committed buffer (the window's contents), opaque, unscaled. */
	bool (*target)(void *handle, uint32_t width, uint32_t height,
		struct haiku_wl_direct_target *target);
	/* After target() returned true, before the frame's commit. */
	void (*presented)(void *handle, int result);
	/* The GPU finished the copies of a HAIKU_WL_DIRECT_PRESENTED_ASYNC
	 * present. Any thread. */
	void (*completed)(void *handle);
};

/* Exported by wayland-server-inproc.so. */
const struct haiku_wl_direct_api *haiku_wl_direct_api(void);

#ifdef __cplusplus
}
#endif

#endif /* HAIKU_WL_DIRECT_H */
