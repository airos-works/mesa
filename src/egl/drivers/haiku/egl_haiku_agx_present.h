/*
 * Copyright 2026, air/OS. SPDX-License-Identifier: MIT
 *
 * Presenting into the screen with Apple's M1 GPU (egl_haiku_agx_present.c):
 * Summit's direct present and a BGLView's frames in a direct window.
 */
#ifndef EGL_HAIKU_AGX_PRESENT_H
#define EGL_HAIKU_AGX_PRESENT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct pipe_fence_handle;
struct pipe_resource;
struct pipe_screen;
struct st_context;
struct haiku_glview_target;

/* As Summit's Mesa patches 06 and 07 have it for Zink (zink_haiku_present.h,
 * the struct summit_haiku_present Summit's web process passes). Version 1
 * is taken, and version 2 without flags: there is no deferred present here
 * (summit_haiku_present_version() says 1). */
struct summit_haiku_present {
   uint32_t version;
   int32_t origin_x, origin_y;
   uint32_t rect_count;
   const int32_t *rects;
   uint32_t front_bytes_per_row;
   void *back_bits;
   uint32_t back_bytes_per_row;
   uint32_t back_width, back_height;
   uint32_t frames_in_flight;
   void (*completed)(void *cookie);
   void *cookie;
   /* version 2 */
   uint32_t flags;
   int (*before_copy)(void *cookie, uint32_t attempt);
};

/* The screens of the GPU (asahi) in this process, the only ones that
 * present this way. */
void haiku_agx_present_add_screen(struct pipe_screen *screen);
bool haiku_agx_present_has_screen(struct pipe_screen *screen);

/* Copies the visible rectangles of image, the colour attachment of the
 * framebuffer object the caller composited into, into the frame buffer and
 * app_server's copy of the screen. The results of
 * summit_haiku_present_framebuffer(): 0 when the copies were submitted, -1
 * bad arguments, -2 an image the copy cannot take, -3 no frame buffer to be
 * had or not the one described, -4 app_server's copy could not be written,
 * -5 nothing visible, -10 not the GPU. */
int haiku_agx_present(struct st_context *st, struct pipe_resource *image,
                      const struct summit_haiku_present *present);

/* A BGLView's frame (image) into the frame buffer where target says, enlarged
 * to target's size; completed(cookie) once the GPU has done it, *fence (if
 * not NULL) is the copy's. 0 when the copy was submitted, negative otherwise
 * (as above). */
int haiku_agx_present_view(struct st_context *st, struct pipe_resource *image,
                           const struct haiku_glview_target *target,
                           void (*completed)(void *cookie), void *cookie,
                           struct pipe_fence_handle **fence);

void haiku_agx_present_wait_idle(void);
/* Waits for the GPU, then lets go of the frame buffer and the staging
 * buffers (of the screen's, or of any for NULL). */
void haiku_agx_present_release(struct pipe_screen *screen);

#ifdef __cplusplus
}
#endif

#endif
