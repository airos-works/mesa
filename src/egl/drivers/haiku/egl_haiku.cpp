/*
 * Mesa 3-D graphics library
 *
 * Copyright (C) 2014 Adrián Arroyo Calle <adrian.arroyocalle@gmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <new>

#include "eglconfig.h"
#include "eglcontext.h"
#include "eglcurrent.h"
#include "egldevice.h"
#include "egldisplay.h"
#include "egldriver.h"
#include "eglimage.h"
#include "egllog.h"
#include "eglsurface.h"
#include "egltypedefs.h"

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "state_tracker/st_context.h"
#include "util/box.h"
#include "util/u_atomic.h"
#include "util/u_inlines.h"
#include "mesa/glapi/glapi/glapi.h"

#include "hgl/hgl_sw_winsys.h"
#include "hgl_context.h"
#ifdef GALLIUM_PANFROST
#include "panfrost/pan_public.h"
#endif
#ifdef GALLIUM_ASAHI
extern "C" {
#include "asahi/drm/asahi_drm_public.h"
}
#include <fcntl.h>
#include <xf86drm.h>
#include "egl_haiku_agx_present.h"
#include "haiku_glview_present.h"
#include "main/mtypes.h"
#include "main/glthread.h"
#include "state_tracker/st_context.h"
#include "c11/threads.h"
#endif

#include <Bitmap.h>

extern "C" {
#include "target-helpers/inline_sw_helper.h"
}

#if MESA_DEBUG
#define TRACE(x...) printf("egl_haiku: " x)
#define CALLED()    TRACE("CALLED: %s\n", __PRETTY_FUNCTION__)
#else
#define TRACE(x...)
#define CALLED()
#endif
#define ERROR(x...) printf("egl_haiku: " x)

_EGL_DRIVER_STANDARD_TYPECASTS(haiku_egl)

struct haiku_egl_display {
   int ref_count;
   bool native_csf;
   struct hgl_display *disp;
};

struct haiku_egl_config {
   _EGLConfig base;
};

struct haiku_egl_context {
   _EGLContext base;
   struct hgl_context *ctx;
};

/* HAIKU_EGL_STATS=<seconds>: every so many seconds a window surface prints
 * its frame rate and where eglSwapBuffers() spent its time (the throttle
 * fence, the presentation) to stderr; the instrumented frame rate of
 * milestone 4 (docs/apple-silicon/LAB.md). */
/* the time the present callback spent mapping the colour buffer (the GPU's
 * copy to linear memory, waited for), for the statistics */
static __thread bigtime_t sPresentMapTime;

struct haiku_egl_stats {
   bigtime_t period, start, last, swap, wait, present, map, max_swap;
   uint32_t frames;
};

struct haiku_egl_surface {
   _EGLSurface base;
   struct hgl_buffer *fb;
   struct pipe_fence_handle *throttle_fence;
   struct haiku_egl_stats stats;
#ifdef GALLIUM_ASAHI
   /* The view's BGLView takes frames straight into the screen when its
    * window is a direct one (haiku_glview_present.h). */
   bool glview;
   /* Held while a frame is presented and front and back change places, and
    * while the last frame is put back from another thread. */
   mtx_t present_lock;
   uint32_t direct_frames;
#endif
};

static void
haiku_stats_init(struct haiku_egl_stats *stats)
{
   memset(stats, 0, sizeof(*stats));
   const char *value = getenv("HAIKU_EGL_STATS");
   if (value != NULL && atof(value) > 0)
      stats->period = bigtime_t(atof(value) * 1000000);
}

static void
haiku_stats_print(struct haiku_egl_surface *surf, bigtime_t now, bool last)
{
   struct haiku_egl_stats *stats = &surf->stats;
   if (stats->frames == 0 || now <= stats->start)
      return;
   double n = stats->frames;
   fprintf(stderr, "haiku egl stats: team %" B_PRId32 " %ux%u %s%u frames in "
      "%.2f s: %.2f frames/s; swap %.3f ms (max %.3f), fence wait %.3f, "
      "present %.3f (map %.3f) ms\n", (int32)getpid(), surf->fb->width, surf->fb->height,
      last ? "last " : "", stats->frames, (now - stats->start) / 1e6,
      n * 1e6 / (now - stats->start), stats->swap / n / 1e3,
      stats->max_swap / 1e3, stats->wait / n / 1e3,
      stats->present / n / 1e3, stats->map / n / 1e3);
   bigtime_t period = stats->period;
   memset(stats, 0, sizeof(*stats));
   stats->period = period;
   stats->start = now;
}

#ifdef GALLIUM_ASAHI
/* libGL's side of haiku_glview_present.h, when it has one (version 1 and
 * up; accept_formats() from version 2). */
static const struct haiku_glview_api *
glview_api(void)
{
   static const struct haiku_glview_api *api = [] {
      typedef const struct haiku_glview_api *(*api_function)(void);
      api_function function = (api_function)dlsym(RTLD_DEFAULT,
                                                  "haiku_glview_api");
      const struct haiku_glview_api *api = function ? function() : NULL;
      return api != NULL && api->version >= 1 ? api : NULL;
   }();
   return api;
}

static void
glview_completed(void *window)
{
   glview_api()->completed(window);
}

static bool
glview_trace(void)
{
   static const bool trace = getenv("HGL_TRACE") != NULL;
   return trace;
}

/* Puts the last frame back into the screen: libGL calls this when the
 * window was uncovered after the program stopped drawing, with the view's
 * context current on this thread. */
static void
glview_represent(void *data)
{
   struct haiku_egl_surface *hgl_surf = (struct haiku_egl_surface *)data;
   _EGLContext *current = _eglGetCurrentContext();
   if (current == NULL || haiku_egl_context(current)->ctx == NULL)
      return;
   struct st_context *st = haiku_egl_context(current)->ctx->st;
   _mesa_glthread_finish(st->ctx);

   const struct haiku_glview_api *api = glview_api();
   void *window = hgl_surf->fb->winsysContext;
   mtx_lock(&hgl_surf->present_lock);
   struct pipe_resource *front = hgl_surf->fb->textures[ST_ATTACHMENT_FRONT_LEFT];
   struct haiku_glview_target target;
   int result = 1;
   if (front != NULL && api->target(window, 0, &target)) {
      result = haiku_agx_present_view(st, front, &target, NULL, NULL, NULL);
      if (result == 0)
         haiku_agx_present_wait_idle();
      api->presented(window, result == 0 ? HAIKU_GLVIEW_PRESENTED
                                         : HAIKU_GLVIEW_NOT_PRESENTED);
   }
   if (glview_trace()) {
      fprintf(stderr, "egl_haiku: the last frame back into the screen: %d "
              "(front %p)\n", result, front);
   }
   mtx_unlock(&hgl_surf->present_lock);
}
#endif

static void update_size(struct hgl_buffer *buffer);

/* GPU rendering with CPU presentation into Haiku's existing window bitmap.
 * A fresh bitmap is published only after the complete transfer is copied, so
 * a window's drawing thread cannot observe an in-progress write. BitmapHook
 * transfers the previous bitmap back to us while holding its own draw lock.
 */
static bool
haiku_present_texture(struct pipe_context *pipe, struct hgl_buffer *buffer,
                      struct pipe_resource *texture)
{
   if (!pipe || !buffer->winsysContext || !texture || texture->width0 == 0 ||
       texture->height0 == 0 || texture->width0 > INT32_MAX ||
       texture->format != PIPE_FORMAT_BGRA8888_UNORM)
      return false;

   const unsigned width = texture->width0, height = texture->height0;
   /* (Filling a bitmap the window gave back, instead of a new one each
    * frame, was tried: no faster on the M1, and it could tear.) */
   BBitmap *bitmap = new(std::nothrow) BBitmap(
      BRect(0, 0, width - 1, height - 1), 0, B_RGBA32);
   if (!bitmap || bitmap->InitCheck() != B_OK) {
      delete bitmap;
      return false;
   }

   const size_t row_bytes = size_t(width) * 4;
   struct pipe_box box;
   u_box_2d(0, 0, width, height, &box);
   struct pipe_transfer *transfer = NULL;
   const bigtime_t map_start = system_time();
   const uint8_t *pixels = static_cast<const uint8_t *>(
      pipe->texture_map(pipe, texture, 0, PIPE_MAP_READ, &box, &transfer));
   sPresentMapTime += system_time() - map_start;
   if (!pixels || transfer->stride < row_bytes ||
       bitmap->BytesPerRow() < int64_t(row_bytes)) {
      if (pixels)
         pipe->texture_unmap(pipe, transfer);
      delete bitmap;
      return false;
   }

   uint8_t *bits = static_cast<uint8_t *>(bitmap->Bits());
   const size_t bpr = bitmap->BytesPerRow();
   if (bpr == row_bytes && transfer->stride == row_bytes) {
      memcpy(bits, pixels, row_bytes * height);
   } else {
      for (unsigned y = 0; y < height; ++y) {
         memcpy(bits + size_t(y) * bpr, pixels + size_t(y) * transfer->stride,
                row_bytes);
         memset(bits + size_t(y) * bpr + row_bytes, 0, bpr - row_bytes);
      }
   }
   pipe->texture_unmap(pipe, transfer);
   delete static_cast<BitmapHook *>(buffer->winsysContext)->SetBitmap(bitmap);
   return true;
}

// #pragma mark EGLSurface

// Called via eglCreateWindowSurface(), drv->CreateWindowSurface().
static _EGLSurface *
haiku_create_window_surface(_EGLDisplay *disp, _EGLConfig *conf,
                            void *native_window, const EGLint *attrib_list)
{
   if (!native_window) {
      _eglError(EGL_BAD_NATIVE_WINDOW, "Haiku EGL needs a BitmapHook");
      return NULL;
   }
   printf("haiku_create_window_surface\n");
   struct haiku_egl_display *hgl_dpy = haiku_egl_display(disp);

   struct haiku_egl_surface *wgl_surf =
      (struct haiku_egl_surface *)calloc(1, sizeof(*wgl_surf));
   if (!wgl_surf)
      return NULL;

   if (!_eglInitSurface(&wgl_surf->base, disp, EGL_WINDOW_BIT, conf,
                        attrib_list, NULL)) {
      free(wgl_surf);
      return NULL;
   }

   struct st_visual visual;
   hgl_get_st_visual(&visual, HGL_DOUBLE | HGL_ALPHA | HGL_DEPTH);

   wgl_surf->fb =
      hgl_create_st_framebuffer(hgl_dpy->disp, &visual, native_window);
   if (!wgl_surf->fb) {
      free(wgl_surf);
      return NULL;
   }

   haiku_stats_init(&wgl_surf->stats);
   wgl_surf->fb->update_size = update_size;
   if (hgl_dpy->native_csf)
      wgl_surf->fb->present = haiku_present_texture;
#ifdef GALLIUM_ASAHI
   mtx_init(&wgl_surf->present_lock, mtx_plain);
   /* The GPU copies the frames into the frame buffer, B_RGB30 too, where
    * libGL's view is in a direct window; HGL_NO_DIRECT_PRESENT=1: never. */
   if (hgl_dpy->native_csf && glview_api() != NULL
       && getenv("HGL_NO_DIRECT_PRESENT") == NULL) {
      wgl_surf->glview = glview_api()->attach(native_window, wgl_surf,
                                              glview_represent);
      if (wgl_surf->glview && glview_api()->version >= 2)
         glview_api()->accept_formats(native_window, HAIKU_GLVIEW_FORMAT_RGB30);
   }
   if (glview_trace()) {
      fprintf(stderr, "egl_haiku: window surface: native %d, libGL's view "
              "%s (version %u), %s\n", hgl_dpy->native_csf,
              glview_api() ? "yes" : "no",
              glview_api() ? glview_api()->version : 0,
              wgl_surf->glview ? "attached" : "not attached");
   }
#endif
   update_size(wgl_surf->fb);
   wgl_surf->base.Width = wgl_surf->fb->newWidth;
   wgl_surf->base.Height = wgl_surf->fb->newHeight;

   // Unset and delete previously set bitmap if any.
   delete ((BitmapHook *)native_window)->SetBitmap(NULL);

   return &wgl_surf->base;
}

static _EGLSurface *
haiku_create_pixmap_surface(_EGLDisplay *disp, _EGLConfig *conf,
                            void *native_pixmap, const EGLint *attrib_list)
{
   printf("haiku_create_pixmap_surface\n");
   return NULL;
}

static _EGLSurface *
haiku_create_pbuffer_surface(_EGLDisplay *disp, _EGLConfig *conf,
                             const EGLint *attrib_list)
{
   printf("haiku_create_pbuffer_surface\n");
   struct haiku_egl_display *hgl_dpy = haiku_egl_display(disp);

   struct haiku_egl_surface *wgl_surf =
      (struct haiku_egl_surface *)calloc(1, sizeof(*wgl_surf));
   if (!wgl_surf)
      return NULL;

   if (!_eglInitSurface(&wgl_surf->base, disp, EGL_PBUFFER_BIT, conf,
                        attrib_list, NULL)) {
      free(wgl_surf);
      return NULL;
   }

   struct st_visual visual;
   hgl_get_st_visual(&visual, HGL_ALPHA | HGL_DEPTH);

   wgl_surf->fb = hgl_create_st_framebuffer(hgl_dpy->disp, &visual, NULL);
   if (!wgl_surf->fb) {
      free(wgl_surf);
      return NULL;
   }
#ifdef GALLIUM_ASAHI
   mtx_init(&wgl_surf->present_lock, mtx_plain);
#endif

   wgl_surf->fb->newWidth = wgl_surf->base.Width;
   wgl_surf->fb->newHeight = wgl_surf->base.Height;
   p_atomic_inc(&wgl_surf->fb->base.stamp);

   return &wgl_surf->base;
}

#ifdef GALLIUM_PANFROST
/* The mali_csf driver publishes its first device here. */
static const char kHaikuDefaultCsfDevice[] = "/dev/graphics/mali_csf/0";
#endif

static EGLBoolean
haiku_destroy_surface(_EGLDisplay *disp, _EGLSurface *surf)
{
   if (_eglPutSurface(surf)) {
      struct haiku_egl_display *hgl_dpy =
         haiku_egl_display(surf->Resource.Display);
      struct haiku_egl_surface *hgl_surf = haiku_egl_surface(surf);
      struct pipe_screen *screen = hgl_dpy->disp->fscreen->screen;
      screen->fence_reference(screen, &hgl_surf->throttle_fence, NULL);
      if (hgl_surf->stats.period > 0)
         haiku_stats_print(hgl_surf, system_time(), true);

      // Unset bitmap to release ownership. Bitmap will be deleted later
      // when destroying framebuffer.
      BitmapHook *bitmapHook = (BitmapHook*)hgl_surf->fb->winsysContext;
#ifdef GALLIUM_ASAHI
      if (hgl_surf->glview) {
         /* nothing more for the view, and its copies done */
         glview_api()->detach(bitmapHook);
         haiku_agx_present_wait_idle();
      }
      mtx_destroy(&hgl_surf->present_lock);
#endif
      if (bitmapHook != NULL) {
         BBitmap *bitmap = bitmapHook->SetBitmap(NULL);
         if (hgl_surf->fb->present)
            delete bitmap;
      }

      hgl_destroy_st_framebuffer(hgl_surf->fb);
      free(surf);
   }
   return EGL_TRUE;
}

static void
update_size(struct hgl_buffer *buffer)
{
   /* An offscreen surface keeps its EGL dimensions and has no BitmapHook. */
   if (!buffer->winsysContext)
      return;

   uint32_t newWidth, newHeight;
   ((BitmapHook *)buffer->winsysContext)->GetSize(newWidth, newHeight);
   if (buffer->newWidth != newWidth || buffer->newHeight != newHeight) {
      /* Software displaytargets own their bitmaps. Detach the borrowed bitmap
       * before drawable validation drops the old texture references on resize.
       * Native presentation bitmaps have an independent lifetime.
       */
      if (!buffer->present)
         ((BitmapHook *)buffer->winsysContext)->SetBitmap(NULL);
      buffer->newWidth = newWidth;
      buffer->newHeight = newHeight;
      p_atomic_inc(&buffer->base.stamp);
   }
}

static EGLBoolean
haiku_query_surface(_EGLDisplay *disp, _EGLSurface *surf, EGLint attribute,
                     EGLint *value)
{
   if (surf->Type == EGL_WINDOW_BIT) {
      struct hgl_buffer *buffer = haiku_egl_surface(surf)->fb;
      update_size(buffer);
      surf->Width = buffer->newWidth;
      surf->Height = buffer->newHeight;
   }
   return _eglQuerySurface(disp, surf, attribute, value);
}

static EGLBoolean
haiku_swap_buffers(_EGLDisplay *disp, _EGLSurface *surf)
{
   /* EGL swaps only window surfaces. Pbuffers retain their contents. */
   if (surf->Type == EGL_PBUFFER_BIT)
      return EGL_TRUE;

   struct haiku_egl_display *hgl_dpy = haiku_egl_display(disp);
   struct haiku_egl_surface *hgl_surf = haiku_egl_surface(surf);
   struct haiku_egl_context *hgl_ctx = haiku_egl_context(surf->CurrentContext);
   if (hgl_ctx == NULL)
      return EGL_FALSE;

   struct st_context *st = hgl_ctx->ctx->st;
   struct pipe_screen *screen = hgl_dpy->disp->fscreen->screen;
   struct haiku_egl_stats *stats = &hgl_surf->stats;
   const bigtime_t swap_start = stats->period > 0 ? system_time() : 0;
   bigtime_t wait_end = swap_start, present_start = swap_start;

   _mesa_glthread_finish(st->ctx);

#ifdef GALLIUM_ASAHI
   /* A context whose work the GPU no longer takes (apple_agx refused it:
    * its work made the GPU fault, or the GPU is lost) draws nothing more:
    * its swaps are paced at 60 a second instead of spinning a core. */
   if (st->pipe->get_device_reset_status != NULL &&
       st->pipe->get_device_reset_status(st->pipe) != PIPE_NO_RESET)
      snooze(16667);
#endif

   struct hgl_buffer *buffer = hgl_surf->fb;
   auto &frontBuffer = buffer->textures[ST_ATTACHMENT_FRONT_LEFT];
   auto &backBuffer = buffer->textures[ST_ATTACHMENT_BACK_LEFT];

   // Inform ST of a flush if double buffering is used
   if (backBuffer != NULL)
      st->pipe->flush_resource(st->pipe, backBuffer);

   struct pipe_fence_handle *new_fence = NULL;
   st_context_flush(st, ST_FLUSH_FRONT, &new_fence, NULL, NULL);
   if (hgl_surf->throttle_fence) {
      if (stats->period > 0)
         present_start = system_time();
      screen->fence_finish(screen, NULL, hgl_surf->throttle_fence,
                           OS_TIMEOUT_INFINITE);
      screen->fence_reference(screen, &hgl_surf->throttle_fence, NULL);
      if (stats->period > 0)
         stats->wait += system_time() - present_start;
   }
   hgl_surf->throttle_fence = new_fence;
   if (stats->period > 0) {
      wait_end = system_time();
      sPresentMapTime = 0;
   }

   // flush back buffer and swap buffers if double buffering is used
   if (backBuffer != NULL) {
      bool direct = false;
#ifdef GALLIUM_ASAHI
      mtx_lock(&hgl_surf->present_lock);
      /* A view in a direct window: the GPU copies the frame straight into
       * the frame buffer, enlarged where the desktop is scaled, and nothing
       * is read back or copied by the processor (egl_haiku_agx_present.c).
       * libGL waits for the blank first when the swap interval asks for
       * it. The next swap waits for this copy (the throttle fence), so the
       * frame after next never draws into a texture still being copied. */
      if (hgl_surf->glview) {
         const struct haiku_glview_api *api = glview_api();
         void *window = buffer->winsysContext;
         struct haiku_glview_target target;
         if (api->target(window, surf->SwapInterval, &target)) {
            struct pipe_fence_handle *copied = NULL;
            int result = haiku_agx_present_view(st, backBuffer, &target,
                                                glview_completed, window,
                                                &copied);
            direct = result == 0;
            api->presented(window, direct ? HAIKU_GLVIEW_PRESENTED_ASYNC
                                          : HAIKU_GLVIEW_NOT_PRESENTED);
            static const bool throttle_on_copy =
               getenv("HAIKU_AGX_PRESENT_THROTTLE") == NULL
               || strcmp(getenv("HAIKU_AGX_PRESENT_THROTTLE"), "0") != 0;
            if (direct && throttle_on_copy) {
               screen->fence_reference(screen, &hgl_surf->throttle_fence, NULL);
               hgl_surf->throttle_fence = copied;
            } else if (copied != NULL) {
               screen->fence_reference(screen, &copied, NULL);
            }
            if (direct)
               hgl_surf->direct_frames++;
            static int said = 1;
            if (result != said && glview_trace()) {
               fprintf(stderr, "egl_haiku: present into the screen: %d "
                       "(%u rects, %ux%u at %d,%d for a %ux%u frame)\n", result,
                       target.rect_count, target.dest_width, target.dest_height,
                       target.origin_x, target.origin_y, backBuffer->width0,
                       backBuffer->height0);
               said = result;
            }
         }
      }
#endif
      if (!direct) {
         if (buffer->present) {
            if (!buffer->present(st->pipe, buffer, backBuffer)) {
#ifdef GALLIUM_ASAHI
               mtx_unlock(&hgl_surf->present_lock);
#endif
               return _eglError(EGL_BAD_ALLOC, "Haiku EGL bitmap presentation failed");
            }
         } else {
            screen->flush_frontbuffer(screen, st->pipe, backBuffer, 0, 0,
                                      buffer->winsysContext, 1, NULL);
         }
      }
      std::swap(frontBuffer, backBuffer);
      p_atomic_inc(&buffer->base.stamp);
#ifdef GALLIUM_ASAHI
      mtx_unlock(&hgl_surf->present_lock);
#endif
   }

   // XXX: right front / back if HGL_STEREO?

   update_size(buffer);

   st_context_invalidate_state(st, ST_INVALIDATE_FB_STATE);

   if (stats->period > 0) {
      bigtime_t now = system_time();
      if (stats->start == 0) {
         /* the first frame starts the count */
         stats->start = now;
      } else {
         stats->frames++;
         stats->swap += now - swap_start;
         stats->present += now - wait_end;
         stats->map += sPresentMapTime;
         stats->max_swap = std::max(stats->max_swap, now - swap_start);
         if (now - stats->start >= stats->period)
            haiku_stats_print(hgl_surf, now, false);
      }
   }

   return EGL_TRUE;
}

// #pragma mark EGLDisplay

static EGLBoolean
haiku_add_configs_for_visuals(_EGLDisplay *disp)
{
   CALLED();

   struct haiku_egl_config *conf;
   conf = (struct haiku_egl_config *)calloc(1, sizeof(*conf));
   if (!conf)
      return _eglError(EGL_BAD_ALLOC, "haiku_add_configs_for_visuals");

   _eglInitConfig(&conf->base, disp, 1);
   TRACE("Config inited\n");

   conf->base.RedSize = 8;
   conf->base.BlueSize = 8;
   conf->base.GreenSize = 8;
   conf->base.LuminanceSize = 0;
   conf->base.AlphaSize = 8;
   conf->base.ColorBufferType = EGL_RGB_BUFFER;
   conf->base.BufferSize = conf->base.RedSize + conf->base.GreenSize +
                           conf->base.BlueSize + conf->base.AlphaSize;
   conf->base.ConfigCaveat = EGL_NONE;
   conf->base.ConfigID = 1;
   conf->base.BindToTextureRGB = EGL_FALSE;
   conf->base.BindToTextureRGBA = EGL_FALSE;
   conf->base.StencilSize = 8;
   conf->base.TransparentType = EGL_NONE;
   conf->base.NativeRenderable = EGL_FALSE;
   conf->base.NativeVisualID = 0;          // No visual
   conf->base.NativeVisualType = EGL_NONE; // No visual
   conf->base.RenderableType = disp->ClientAPIs;
   conf->base.SampleBuffers = 0; // TODO: How to get the right value ?
   conf->base.Samples = conf->base.SampleBuffers == 0 ? 0 : 0;
   conf->base.DepthSize = 24;
   conf->base.Level = 0;
   struct pipe_screen *screen = haiku_egl_display(disp)->disp->fscreen->screen;
   unsigned max_size = screen->caps.max_texture_2d_size;
   conf->base.MaxPbufferWidth = std::min<unsigned>(max_size, _EGL_MAX_PBUFFER_WIDTH);
   conf->base.MaxPbufferHeight = std::min<unsigned>(max_size, _EGL_MAX_PBUFFER_HEIGHT);
   conf->base.MaxPbufferPixels = conf->base.MaxPbufferWidth * conf->base.MaxPbufferHeight;
   conf->base.SurfaceType = EGL_PBUFFER_BIT | EGL_WINDOW_BIT;
#ifdef GALLIUM_ASAHI
   /* eglSwapInterval: 0 does not wait, 1 waits for the display's blank
    * (libGL's, before a frame goes into the screen) */
   conf->base.MinSwapInterval = 0;
   conf->base.MaxSwapInterval = 1;
#endif

   TRACE("Config configuated\n");
   if (!_eglValidateConfig(&conf->base, EGL_FALSE)) {
      _eglLog(_EGL_DEBUG, "Haiku: failed to validate config");
      goto cleanup;
   }
   TRACE("Validated config\n");

   _eglLinkConfig(&conf->base);
   if (!_eglGetArraySize(disp->Configs)) {
      _eglLog(_EGL_WARNING, "Haiku: failed to create any config");
      goto cleanup;
   }
   TRACE("Config successful\n");

   return EGL_TRUE;

cleanup:
   free(conf);
   return EGL_FALSE;
}

static void
haiku_display_destroy(_EGLDisplay *disp)
{
   if (!disp)
      return;

   struct haiku_egl_display *hgl_dpy = haiku_egl_display(disp);

   assert(hgl_dpy->ref_count > 0);
   if (!p_atomic_dec_zero(&hgl_dpy->ref_count))
      return;

   _eglCleanupDisplay(disp);
   struct pipe_screen *screen = hgl_dpy->disp->fscreen->screen;
#ifdef GALLIUM_ASAHI
   haiku_agx_present_release(screen);
#endif
   hgl_destroy_display(hgl_dpy->disp);
   hgl_dpy->disp = NULL;
   screen->destroy(screen); // destroy will deallocate object

   free(hgl_dpy);
   disp->DriverData = NULL;
}

#ifdef GALLIUM_ASAHI
/* The apple_agx driver publishes its device here. */
static const char kHaikuDefaultAgxDevice[] = "/dev/graphics/apple_agx/0";

/* The device to use (HAIKU_AGX_DEVICE: another one; "none" or "softpipe":
 * none), opened, if it answers: published, its firmware running (not
 * "start false", not crashed); -1 otherwise. */
static int
haiku_asahi_open_device(void)
{
   const char *device = getenv("HAIKU_AGX_DEVICE");
   if (device == NULL || *device == '\0')
      device = kHaikuDefaultAgxDevice;
   if (device[0] != '/' || access(device, R_OK | W_OK) != 0)
      return -1;
   int fd = open(device, O_RDWR | O_CLOEXEC);
   if (fd < 0)
      return -1;
   drmVersionPtr version = drmGetVersion(fd);
   if (version == NULL) {
      close(fd);
      return -1;
   }
   drmFreeVersion(version);
   return fd;
}

/* For libglvnd (eglglvnd.c), asked once per process: whether this vendor
 * offers a display. HAIKU_AGX_DEVICE=softpipe: always, drawn by this
 * Mesa's softpipe (to compare with the GPU). */
extern "C" bool
haiku_egl_asahi_device_answers(void)
{
   static int answers = -1;
   if (answers < 0) {
      const char *device = getenv("HAIKU_AGX_DEVICE");
      int fd = haiku_asahi_open_device();
      answers = fd >= 0 || (device != NULL && strcmp(device, "softpipe") == 0);
      if (fd >= 0)
         close(fd);
   }
   return answers > 0;
}

static struct pipe_screen *
haiku_asahi_screen_create(_EGLDisplay *disp)
{
   if (disp->Options.ForceSoftware)
      return NULL;
   /* A device that does not answer leaves no descriptor open (Mesa's
    * screen cache keeps the duplicate of one it failed on). */
   int fd = haiku_asahi_open_device();
   if (fd < 0)
      return NULL;
   /* the winsys keeps a duplicate of the descriptor */
   struct pipe_screen *screen = asahi_drm_screen_create(fd, NULL);
   close(fd);
   if (screen != NULL)
      haiku_agx_present_add_screen(screen);
   return screen;
}
#endif

static EGLBoolean
haiku_initialize_impl(_EGLDisplay *disp, void *platformDisplay)
{
   struct haiku_egl_display *hgl_dpy;

   hgl_dpy =
      (struct haiku_egl_display *)calloc(1, sizeof(struct haiku_egl_display));
   if (!hgl_dpy)
      return _eglError(EGL_BAD_ALLOC, "eglInitialize");

   hgl_dpy->ref_count = 1;
   disp->DriverData = (void *)hgl_dpy;

   struct pipe_screen *screen = NULL;
#ifdef GALLIUM_ASAHI
   /* Apple's M1 GPU (apple_agx): whenever its driver publishes the device
    * and the firmware runs; HAIKU_AGX_DEVICE names another device, or
    * "none"/"softpipe" for software. Through libglvnd this vendor offers
    * no display where the device does not answer (eglglvnd.c); called
    * otherwise, or should the device go away in between, this Mesa's own
    * softpipe draws. */
   screen = haiku_asahi_screen_create(disp);
   if (screen)
      hgl_dpy->native_csf = true;
   if (!screen)
#endif
   {
#ifdef GALLIUM_PANFROST
      const char *device = getenv("HAIKU_CSF_DEVICE");
      bool explicit_device = device != NULL && *device != '\0';
      if (!explicit_device && !disp->Options.ForceSoftware
          && access(kHaikuDefaultCsfDevice, R_OK | W_OK) == 0) {
         /* System default: the Mali CSF device whenever the driver published it. */
         device = kHaikuDefaultCsfDevice;
      }
      if (device != NULL && *device != '\0') {
         hgl_dpy->native_csf = true;
         /* An explicit native device must never become a software fallback. */
         if (!disp->Options.ForceSoftware)
            screen = panfrost_haiku_screen_create(device);
         if (screen == NULL && !explicit_device) {
            /* The default device did not come up: software, as without a device. */
            hgl_dpy->native_csf = false;
            device = NULL;
         }
      }
      if (device == NULL || *device == '\0')
#endif
      {
         struct sw_winsys *winsys = hgl_create_sw_winsys();
         if (winsys) {
            screen = sw_screen_create(winsys);
            if (!screen)
               winsys->destroy(winsys);
         }
      }
   }
   if (!screen) {
      free(hgl_dpy);
      disp->DriverData = NULL;
      return _eglError(EGL_NOT_INITIALIZED, "Haiku screen creation failed");
   }
   hgl_dpy->disp = hgl_create_display(screen);
   if (!hgl_dpy->disp) {
      screen->destroy(screen);
      free(hgl_dpy);
      disp->DriverData = NULL;
      return _eglError(EGL_BAD_ALLOC, "Haiku display creation failed");
   }

   struct st_config_options options = {};
   int gl_core, gl_compat, gles1, gles2;
   st_api_query_versions(hgl_dpy->disp->fscreen, &options,
                        &gl_core, &gl_compat, &gles1, &gles2);
   disp->ClientAPIs = 0;
   if (_eglIsApiValid(EGL_OPENGL_API) && (gl_core || gl_compat))
      disp->ClientAPIs |= EGL_OPENGL_BIT;
   if (_eglIsApiValid(EGL_OPENGL_ES_API)) {
      if (gles1 >= 10)
         disp->ClientAPIs |= EGL_OPENGL_ES_BIT;
      if (gles2 >= 20)
         disp->ClientAPIs |= EGL_OPENGL_ES2_BIT;
      if (gles2 >= 30)
         disp->ClientAPIs |= EGL_OPENGL_ES3_BIT_KHR;
   }

   disp->Extensions.KHR_no_config_context = EGL_TRUE;
   disp->Extensions.KHR_surfaceless_context = EGL_TRUE;

   /* Report back to EGL the bitmask of priorities supported */
   disp->Extensions.IMG_context_priority =
      hgl_dpy->disp->fscreen->screen->caps.context_priority_mask;
   disp->Extensions.NV_context_priority_realtime =
      disp->Extensions.IMG_context_priority &
      (1 << __EGL_CONTEXT_PRIORITY_REALTIME_BIT);

   disp->Extensions.KHR_create_context = EGL_TRUE;
   disp->Extensions.EXT_create_context_robustness =
      hgl_dpy->disp->fscreen->screen->caps.device_reset_status_query &&
      hgl_dpy->disp->fscreen->screen->caps.robust_buffer_access_behavior;
   disp->RobustBufferAccess =
      hgl_dpy->disp->fscreen->screen->caps.robust_buffer_access_behavior;

   if (!disp->ClientAPIs || !haiku_add_configs_for_visuals(disp)) {
      haiku_display_destroy(disp);
      return _eglError(EGL_NOT_INITIALIZED, "Haiku EGL configuration failed");
   }

   return EGL_TRUE;
}

static EGLBoolean
haiku_initialize(_EGLDisplay *disp)
{
   EGLBoolean ret = EGL_FALSE;
   struct haiku_egl_display *hgl_dpy = haiku_egl_display(disp);

   if (hgl_dpy) {
      p_atomic_inc(&hgl_dpy->ref_count);
      return EGL_TRUE;
   }

   switch (disp->Platform) {
   case _EGL_PLATFORM_SURFACELESS:
   case _EGL_PLATFORM_HAIKU:
      ret = haiku_initialize_impl(disp, NULL);
      break;
   case _EGL_PLATFORM_DEVICE:
      ret = haiku_initialize_impl(disp, disp->PlatformDisplay);
      break;
   default:
      UNREACHABLE("Callers ensure we cannot get here.");
      return EGL_FALSE;
   }

   if (!ret)
      return EGL_FALSE;

   hgl_dpy = haiku_egl_display(disp);

   return EGL_TRUE;
}

static EGLBoolean
haiku_terminate(_EGLDisplay *disp)
{
   /* Bound resources keep their display reference until they are unbound. */
   _eglReleaseDisplayResources(disp);
   haiku_display_destroy(disp);
   return EGL_TRUE;
}

// #pragma mark EGLContext

static _EGLContext *
haiku_create_context(_EGLDisplay *disp, _EGLConfig *conf,
                     _EGLContext *share_list, const EGLint *attrib_list)
{
   CALLED();

   struct haiku_egl_display *hgl_dpy = haiku_egl_display(disp);

   struct st_context_attribs attribs = {};
   enum st_context_error error = ST_CONTEXT_SUCCESS;
   hgl_get_st_visual(&attribs.visual, HGL_DOUBLE | HGL_ALPHA | HGL_DEPTH);

   struct haiku_egl_context *context =
      (struct haiku_egl_context *)calloc(1, sizeof(*context));
   if (!context) {
      _eglError(EGL_BAD_ALLOC, "haiku_create_context");
      return NULL;
   }

   if (!_eglInitContext(&context->base, disp, conf, share_list, attrib_list))
      goto cleanup;

   attribs.major = context->base.ClientMajorVersion;
   attribs.minor = context->base.ClientMinorVersion;
   switch (context->base.ClientAPI) {
   case EGL_OPENGL_ES_API:
      attribs.profile = attribs.major == 1 ? API_OPENGLES : API_OPENGLES2;
      break;
   case EGL_OPENGL_API:
      if (((attribs.major > 3 || (attribs.major == 3 && attribs.minor >= 2)) &&
           context->base.Profile == EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR) ||
          (attribs.major == 3 && attribs.minor == 1))
         attribs.profile = API_OPENGL_CORE;
      else
         attribs.profile = API_OPENGL_COMPAT;
      break;
   default:
      _eglError(EGL_BAD_PARAMETER, "Haiku EGL client API");
      goto cleanup;
   }
   if (context->base.Flags & EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE_BIT_KHR)
      attribs.flags |= ST_CONTEXT_FLAG_FORWARD_COMPATIBLE;
   if (context->base.Flags & EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR)
      attribs.flags |= ST_CONTEXT_FLAG_DEBUG;
   if (context->base.Flags & EGL_CONTEXT_OPENGL_ROBUST_ACCESS_BIT_KHR)
      attribs.context_flags |= PIPE_CONTEXT_ROBUST_BUFFER_ACCESS;
   if (context->base.ResetNotificationStrategy != EGL_NO_RESET_NOTIFICATION)
      attribs.context_flags |= PIPE_CONTEXT_LOSE_CONTEXT_ON_RESET;
   if (context->base.NoError)
      attribs.flags |= ST_CONTEXT_FLAG_NO_ERROR;
   if (context->base.ReleaseBehavior == EGL_CONTEXT_RELEASE_BEHAVIOR_NONE_KHR)
      attribs.flags |= ST_CONTEXT_FLAG_RELEASE_NONE;
   switch (context->base.ContextPriority) {
   case EGL_CONTEXT_PRIORITY_LOW_IMG:
      attribs.context_flags |= PIPE_CONTEXT_LOW_PRIORITY;
      break;
   case EGL_CONTEXT_PRIORITY_HIGH_IMG:
      attribs.context_flags |= PIPE_CONTEXT_HIGH_PRIORITY;
      break;
   case EGL_CONTEXT_PRIORITY_REALTIME_NV:
      attribs.context_flags |= PIPE_CONTEXT_REALTIME_PRIORITY;
      break;
   }

   context->ctx = hgl_create_context_attribs(
      hgl_dpy->disp, &attribs,
      share_list == NULL ? NULL : haiku_egl_context(share_list)->ctx->st, &error);
   if (context->ctx == NULL) {
      _eglError(error == ST_CONTEXT_ERROR_NO_MEMORY ? EGL_BAD_ALLOC : EGL_BAD_MATCH,
                "Haiku EGL context creation failed");
      goto cleanup;
   }

   return &context->base;

cleanup:
   free(context);
   return NULL;
}

static EGLBoolean
haiku_destroy_context(_EGLDisplay *disp, _EGLContext *ctx)
{
   if (_eglPutContext(ctx)) {
      struct haiku_egl_context *hgl_ctx = haiku_egl_context(ctx);
      hgl_destroy_context(hgl_ctx->ctx);
      free(ctx);
      ctx = NULL;
   }
   return EGL_TRUE;
}

static EGLBoolean
haiku_make_current(_EGLDisplay *disp, _EGLSurface *dsurf, _EGLSurface *rsurf,
                   _EGLContext *ctx)
{
   CALLED();

   struct haiku_egl_context *hgl_ctx = haiku_egl_context(ctx);
   struct haiku_egl_surface *hgl_dsurf = haiku_egl_surface(dsurf);
   struct haiku_egl_surface *hgl_rsurf = haiku_egl_surface(rsurf);
   _EGLContext *old_ctx;
   _EGLSurface *old_dsurf, *old_rsurf;

   if (!_eglBindContext(ctx, dsurf, rsurf, &old_ctx, &old_dsurf, &old_rsurf))
      return EGL_FALSE;

   if (old_ctx == ctx && old_dsurf == dsurf && old_rsurf == rsurf) {
      _eglPutSurface(old_dsurf);
      _eglPutSurface(old_rsurf);
      _eglPutContext(old_ctx);
      return EGL_TRUE;
   }

   _EGLDisplay *old_disp = old_ctx ? old_ctx->Resource.Display : NULL;
   if (old_ctx && old_ctx->ReleaseBehavior == EGL_CONTEXT_RELEASE_BEHAVIOR_FLUSH_KHR) {
      struct st_context *st = haiku_egl_context(old_ctx)->ctx->st;
      _mesa_glthread_finish(st->ctx);
      st_context_flush(st, 0, NULL, NULL, NULL);
   }

   if (hgl_dsurf)
      update_size(hgl_dsurf->fb);
   if (hgl_rsurf && hgl_rsurf != hgl_dsurf)
      update_size(hgl_rsurf->fb);

   if (!st_api_make_current(hgl_ctx ? hgl_ctx->ctx->st : NULL,
                            hgl_dsurf ? &hgl_dsurf->fb->base : NULL,
                            hgl_rsurf ? &hgl_rsurf->fb->base : NULL)) {
      _EGLContext *tmp_ctx;
      _EGLSurface *tmp_draw, *tmp_read;
      _eglBindContext(old_ctx, old_dsurf, old_rsurf,
                      &tmp_ctx, &tmp_draw, &tmp_read);
      assert(tmp_ctx == ctx && tmp_draw == dsurf && tmp_read == rsurf);
      _eglPutContext(tmp_ctx);
      _eglPutSurface(tmp_draw);
      _eglPutSurface(tmp_read);

      bool restored = st_api_make_current(
         old_ctx ? haiku_egl_context(old_ctx)->ctx->st : NULL,
         old_dsurf ? &haiku_egl_surface(old_dsurf)->fb->base : NULL,
         old_rsurf ? &haiku_egl_surface(old_rsurf)->fb->base : NULL);
      _eglPutContext(old_ctx);
      _eglPutSurface(old_dsurf);
      _eglPutSurface(old_rsurf);
      if (restored)
         return _eglError(EGL_BAD_MATCH, "Haiku EGL framebuffer binding failed");

      /* If restoration also fails, leave both EGL and GL unbound. */
      _eglBindContext(NULL, NULL, NULL, &old_ctx, &old_dsurf, &old_rsurf);
      st_api_make_current(NULL, NULL, NULL);
      haiku_destroy_surface(old_disp, old_dsurf);
      haiku_destroy_surface(old_disp, old_rsurf);
      haiku_destroy_context(old_disp, old_ctx);
      if (old_disp)
         haiku_display_destroy(old_disp);
      return _eglError(EGL_BAD_MATCH, "Haiku EGL context restoration failed");
   }

   if (ctx)
      p_atomic_inc(&haiku_egl_display(disp)->ref_count);
   if (old_dsurf != NULL)
      haiku_destroy_surface(old_disp, old_dsurf);
   if (old_rsurf != NULL)
      haiku_destroy_surface(old_disp, old_rsurf);
   if (old_ctx != NULL) {
      haiku_destroy_context(old_disp, old_ctx);
      haiku_display_destroy(old_disp);
   }

   return EGL_TRUE;
}

#ifdef GALLIUM_ASAHI
/* The interval is the surface's (_EGLSurface::SwapInterval), honoured by
 * libGL's target() at each swap that goes into the screen. */
static EGLBoolean
haiku_swap_interval(_EGLDisplay *disp, _EGLSurface *surf, EGLint interval)
{
   return EGL_TRUE;
}

/* Summit's direct present (Summit's Mesa patch 06, as Zink, the V3D and
 * Panfrost have it): with a direct window on the screen, the web process
 * has each composited frame copied by the GPU into the frame buffer and
 * app_server's copy of the screen instead of reading it back; see
 * egl_haiku_agx_present.c. Summit finds these in the first image whose name
 * has "libEGL_mesa" in it (this library is libEGL_mesa_asahi.so.0). The
 * framebuffer object must be bound for drawing. 0 when the copies were
 * submitted, a negative number when the caller has to present some other
 * way (-10: no current context of the GPU, -11: that framebuffer object is
 * not bound or has no colour renderbuffer). HAIKU_AGX_DIRECT_PRESENT=0
 * refuses. */
extern "C" PUBLIC int
summit_haiku_present_framebuffer(unsigned framebuffer,
                                 const struct summit_haiku_present *present)
{
   static const bool enabled = [] {
      const char *value = getenv("HAIKU_AGX_DIRECT_PRESENT");
      return !value || strcmp(value, "0");
   }();
   struct st_context *st = st_api_get_current();
   if (!enabled || !st || !haiku_agx_present_has_screen(st->screen))
      return -10;
   struct gl_context *ctx = st->ctx;
   if (ctx->GLThread.enabled)
      _mesa_glthread_finish(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   if (!fb || !framebuffer || fb->Name != framebuffer)
      return -11;
   struct gl_renderbuffer *rb = fb->Attachment[BUFFER_COLOR0].Renderbuffer;
   if (!rb || !rb->texture)
      return -11;
   return haiku_agx_present(st, rb->texture, present);
}

extern "C" PUBLIC void
summit_haiku_present_wait_idle(void)
{
   haiku_agx_present_wait_idle();
}

extern "C" PUBLIC void
summit_haiku_present_release(void)
{
   haiku_agx_present_release(NULL);
}

/* The highest struct summit_haiku_present version taken: no deferred
 * presents here. */
extern "C" PUBLIC int
summit_haiku_present_version(void)
{
   return 1;
}
#endif

extern "C" const _EGLDriver _eglDriver = {
   .Initialize = haiku_initialize,
   .Terminate = haiku_terminate,
   .CreateContext = haiku_create_context,
   .DestroyContext = haiku_destroy_context,
   .MakeCurrent = haiku_make_current,
   .CreateWindowSurface = haiku_create_window_surface,
   .CreatePixmapSurface = haiku_create_pixmap_surface,
   .CreatePbufferSurface = haiku_create_pbuffer_surface,
   .DestroySurface = haiku_destroy_surface,
   .QuerySurface = haiku_query_surface,
#ifdef GALLIUM_ASAHI
   .SwapInterval = haiku_swap_interval,
#endif
   .SwapBuffers = haiku_swap_buffers,
};
