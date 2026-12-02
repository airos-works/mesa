/*
 * Copyright 2026, air/OS. SPDX-License-Identifier: MIT
 *
 * Presenting a finished frame straight into the screen with Apple's M1 GPU
 * (the apple_agx driver, Mesa's asahi): Summit's web process through the
 * summit_haiku_present_* entry points the image's other Mesas export
 * (Zink's, the Raspberry Pi's V3D, the ROCK 5's Panfrost: this is the
 * Panfrost one's shape, egl_haiku_panfrost_present.c on the fork's
 * rock5 branch), and BGLView's frames in a direct window
 * (haiku_glview_present.h), where they are otherwise read back and handed
 * to app_server as bitmaps.
 *
 * The screen is the boot frame buffer (iBoot's, 30 bits a pixel on the
 * iMac: B_RGB30), which app_server draws on through the framebuffer driver
 * and apple_dcp keeps as its layer. apple_agx hands it out as a buffer
 * object (APPLE_AGX_HAIKU_NR_FRAME_BUFFER): it is physically contiguous and
 * 16 KiB aligned, as the GPU's pages want. One compute dispatch copies each
 * visible rectangle of the frame into it, pixel by pixel in the frame
 * buffer's format, enlarged on the way where the desktop is scaled: outside
 * the rectangles the frame buffer holds other windows, and a render
 * target's tile store would write whole tiles. The GPU's mappings of user
 * memory are uncached for it (no line of a neighbour is written back).
 *
 * app_server's copy of the screen (its back buffer, memory of its heap) is
 * not made of 16 KiB pages the GPU could map. Summit's presents copy its
 * rectangles into a staging buffer in the same dispatch, which a helper
 * thread copies into app_server's copy once the GPU is done; BGLView's
 * presents leave app_server's copy out of date there and say so
 * (BDirectWindow::MarkDrawingBitsStale(), libGL's part).
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include <apple_agx_haiku.h>

#include "cso_cache/cso_context.h"
#include "compiler/nir/nir_builder.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_sampler.h"
#include "main/mtypes.h"
#include "state_tracker/st_atom.h"
#include "state_tracker/st_context.h"

#include "asahi/agx_public.h"

#include "egl_haiku_agx_present.h"
#include "haiku_glview_present.h"

#define MAX_RECTS 256
#define MAX_COPIES (2 * MAX_RECTS)
#define MAX_QUEUED 4
#define BLOCK_WIDTH 16
#define BLOCK_HEIGHT 4
#define PIXELS_PER_INVOCATION 4
#define GROUP_PIXELS (BLOCK_WIDTH * PIXELS_PER_INVOCATION)
#define MAX_GRID_X 32768
#define MAX_SCREENS 4

enum copy_target { TARGET_FRONT = 0, TARGET_STAGING = 1 };
enum copy_format { FORMAT_BGRA8888 = 0, FORMAT_RGB30 = 1 };

/* The dispatch's parameters (constant buffer 0): a header, then the copies
 * in the order of their first workgroups. Each workgroup copies
 * GROUP_PIXELS x BLOCK_HEIGHT pixels of one copy. Pixel (x, y) of a copy is
 * the image's texel at normalized (u0 + x du, v0 + y dv), stored at
 * offset + y stride + 4 x of its target. */
struct copy_header {
   uint32_t count, grid_x, total_groups, pad;
};

struct copy_entry {
   uint32_t width, height, offset, stride;
   uint32_t target, format, groups_x, first_group;
   float u0, v0, du, dv;
};

#define HEADER_BYTES ((int)sizeof(struct copy_header))
#define ENTRY_BYTES ((int)sizeof(struct copy_entry))
#define FIRST_GROUP_OFFSET 28

_Static_assert(sizeof(struct copy_header) == 16, "vec4 header");
_Static_assert(sizeof(struct copy_entry) == 48, "three vec4 a copy");
_Static_assert(offsetof(struct copy_entry, first_group) == FIRST_GROUP_OFFSET,
               "the binary search's field");

struct params {
   struct copy_header header;
   struct copy_entry copies[MAX_COPIES];
};

/* Rows of a staging buffer that go into app_server's copy. */
struct back_copy {
   uint32_t source, destination, bytes, rows, destination_stride;
};

struct staging {
   struct pipe_resource *buffer;
   uint8_t *map;
   uint32_t size;
};

struct completion {
   struct pipe_fence_handle *fence;
   bigtime_t submitted;
   void (*completed)(void *cookie);
   void *cookie;
   uint8_t *back_bits; /* NULL: nothing to copy */
   const uint8_t *staging;
   unsigned back_count;
   struct back_copy back[MAX_RECTS];
};

static struct {
   pthread_mutex_t lock;
   pthread_cond_t changed;
   struct pipe_screen *screens[MAX_SCREENS];
   struct pipe_screen *screen;

   /* The compute shader, for the context it was made with. */
   struct pipe_context *shader_pipe;
   void *shader;

   /* The frame buffer as a GPU buffer, and where its pixels are. */
   struct pipe_resource *front;
   struct apple_agx_haiku_frame_buffer front_info;
   bigtime_t front_refused_at;

   /* One staging buffer per queue slot, for app_server's copy. */
   struct staging staging[MAX_QUEUED];

   struct params params;
   struct completion queue[MAX_QUEUED];
   unsigned queue_head, queue_count;
   uint64_t submitted, finished;
   bool thread_started;
   pthread_t thread;
} state = {
   .lock = PTHREAD_MUTEX_INITIALIZER,
   .changed = PTHREAD_COND_INITIALIZER,
};


/* HAIKU_AGX_PRESENT_TRACE=1: where each present's time goes, every 100. */
static bool
trace_enabled(void)
{
   static int enabled = -1;
   if (enabled < 0) {
      const char *value = getenv("HAIKU_AGX_PRESENT_TRACE");
      enabled = value && strcmp(value, "0") != 0;
   }
   return enabled;
}

static struct {
   unsigned count;
   bigtime_t dispatch, gpu, back;
   uint64_t pixels;
} trace;

static void
trace_add(bigtime_t *field, bigtime_t time)
{
   if (trace_enabled())
      p_atomic_add(field, time);
}


void
haiku_agx_present_add_screen(struct pipe_screen *screen)
{
   pthread_mutex_lock(&state.lock);
   for (unsigned i = 0; i < MAX_SCREENS; i++) {
      if (state.screens[i] == NULL || state.screens[i] == screen) {
         state.screens[i] = screen;
         break;
      }
   }
   pthread_mutex_unlock(&state.lock);
}


bool
haiku_agx_present_has_screen(struct pipe_screen *screen)
{
   bool found = false;
   pthread_mutex_lock(&state.lock);
   for (unsigned i = 0; i < MAX_SCREENS && !found; i++)
      found = screen != NULL && state.screens[i] == screen;
   pthread_mutex_unlock(&state.lock);
   return found;
}


static void *
completion_thread(void *data)
{
   (void)data;
   pthread_mutex_lock(&state.lock);
   for (;;) {
      while (state.queue_count == 0)
         pthread_cond_wait(&state.changed, &state.lock);
      struct completion *entry = &state.queue[state.queue_head];
      struct pipe_screen *screen = state.screen;
      pthread_mutex_unlock(&state.lock);

      if (entry->fence != NULL) {
         screen->fence_finish(screen, NULL, entry->fence, OS_TIMEOUT_INFINITE);
         screen->fence_reference(screen, &entry->fence, NULL);
      }
      bigtime_t done = system_time();
      trace_add(&trace.gpu, done - entry->submitted);
      /* The GPU's writes are coherent with the processor's caches. */
      if (entry->back_bits != NULL) {
         for (unsigned i = 0; i < entry->back_count; i++) {
            const struct back_copy *copy = &entry->back[i];
            const uint8_t *source = entry->staging + copy->source;
            uint8_t *destination = entry->back_bits + copy->destination;
            for (uint32_t row = 0; row < copy->rows; row++) {
               memcpy(destination, source, copy->bytes);
               source += copy->bytes;
               destination += copy->destination_stride;
            }
         }
      }
      trace_add(&trace.back, system_time() - done);
      if (trace_enabled() && p_atomic_inc_return(&trace.count) % 100 == 0) {
         fprintf(stderr, "haiku agx present: per present %.3f ms dispatch, "
                 "%.3f ms submit to done, %.3f ms app_server's copy, "
                 "%.2f Mpx\n", trace.dispatch / 100000.0, trace.gpu / 100000.0,
                 trace.back / 100000.0, trace.pixels / 100.0e6);
         trace.dispatch = trace.gpu = trace.back = 0;
         trace.pixels = 0;
      }
      if (entry->completed != NULL)
         entry->completed(entry->cookie);

      pthread_mutex_lock(&state.lock);
      state.queue_head = (state.queue_head + 1) % MAX_QUEUED;
      state.queue_count--;
      state.finished++;
      pthread_cond_broadcast(&state.changed);
   }
   return NULL;
}


/* With the lock held: until the GPU has finished every present, so that
 * nothing still writes memory that is let go of. */
static void
wait_idle_locked(void)
{
   while (state.submitted != state.finished)
      pthread_cond_wait(&state.changed, &state.lock);
}


static void
drop_front(void)
{
   wait_idle_locked();
   pipe_resource_reference(&state.front, NULL);
   memset(&state.front_info, 0, sizeof(state.front_info));
}


static void
drop_staging(void)
{
   wait_idle_locked();
   for (unsigned i = 0; i < MAX_QUEUED; i++) {
      pipe_resource_reference(&state.staging[i].buffer, NULL);
      state.staging[i].map = NULL;
      state.staging[i].size = 0;
   }
}


/* The frame buffer as a GPU buffer; bytes_per_row 0 takes it as it is. */
static bool
acquire_front(uint32_t bytes_per_row)
{
   if (state.front == NULL) {
      const bigtime_t now = system_time();
      /* Asking costs a round trip; after a refusal, later. */
      if (state.front_refused_at != 0 && now - state.front_refused_at < 1000000)
         return false;
      state.front = agx_haiku_frame_buffer_create(state.screen,
                                                  &state.front_info);
      const struct apple_agx_haiku_frame_buffer *info = &state.front_info;
      if (state.front != NULL
          && (info->width == 0 || info->height == 0
              || (info->depth != 30 && info->depth != 32)
              || info->bytes_per_row < info->width * 4
              || info->offset + (uint64_t)info->bytes_per_row * info->height
                 > state.front->width0)) {
         pipe_resource_reference(&state.front, NULL);
      }
      if (state.front == NULL) {
         state.front_refused_at = now;
         if (trace_enabled())
            fprintf(stderr, "haiku agx present: no frame buffer (%s)\n",
                    strerror(errno));
         return false;
      }
      state.front_refused_at = 0;
      if (trace_enabled()) {
         fprintf(stderr, "haiku agx present: frame buffer %ux%u, %u bytes a "
                 "row, depth %u, at %#llx\n", info->width, info->height,
                 info->bytes_per_row, info->depth,
                 (unsigned long long)info->physical);
      }
   }
   return bytes_per_row == 0 || bytes_per_row == state.front_info.bytes_per_row;
}


static bool
acquire_staging(unsigned slot, uint32_t size)
{
   struct staging *staging = &state.staging[slot];
   if (staging->buffer != NULL && staging->size >= size)
      return true;
   pipe_resource_reference(&staging->buffer, NULL);
   staging->map = NULL;
   staging->size = 0;
   /* grows in steps of 4 MiB */
   size = align(size, 4 << 20);
   struct pipe_resource templ = {
      .target = PIPE_BUFFER,
      .format = PIPE_FORMAT_R8_UNORM,
      .width0 = size,
      .height0 = 1,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_SHADER_BUFFER,
      .usage = PIPE_USAGE_STAGING,
   };
   staging->buffer = state.screen->resource_create(state.screen, &templ);
   if (staging->buffer == NULL)
      return false;
   staging->map = agx_haiku_resource_cpu_map(staging->buffer);
   if (staging->map == NULL) {
      pipe_resource_reference(&staging->buffer, NULL);
      return false;
   }
   staging->size = size;
   return true;
}


static nir_def *
load_params(nir_builder *b, unsigned components, nir_def *offset)
{
   return nir_load_ubo(b, components, 32, nir_imm_int(b, 0), offset,
                       .align_mul = 4, .align_offset = 0, .range = ~0);
}


/* Stores the invocation's pixels at start in SSBO index: all four with one
 * store when they are inside the copy, else the ones that are, one by one. */
static void
store_pixels(nir_builder *b, unsigned index, nir_def *start, nir_def *all,
             nir_def **pixels, nir_def *whole, nir_def *first, nir_def *width)
{
   nir_def *buffer = nir_imm_int(b, index);
   nir_push_if(b, whole);
   nir_store_ssbo(b, all, buffer, start,
                  .write_mask = (1 << PIXELS_PER_INVOCATION) - 1, .align_mul = 4);
   nir_push_else(b, NULL);
   for (int k = 0; k < PIXELS_PER_INVOCATION - 1; k++) {
      nir_push_if(b, nir_ult(b, nir_iadd_imm(b, first, k), width));
      nir_store_ssbo(b, pixels[k], buffer, nir_iadd_imm(b, start, 4 * k),
                     .write_mask = 0x1, .align_mul = 4);
      nir_pop_if(b, NULL);
   }
   nir_pop_if(b, NULL);
}


/* 8 bits of a channel (0 to 255) as app_server makes 10 bits of them
 * (HWInterface::_CopyToFront(): value * 1023 / 255). */
static nir_def *
ten_bits(nir_builder *b, nir_def *byte)
{
   return nir_udiv_imm(b, nir_imul_imm(b, byte, 1023), 255);
}


/* One workgroup a GROUP_PIXELS x BLOCK_HEIGHT block of one copy: the copy is
 * found by a binary search of the copies' first workgroups. */
static void *
create_shader(struct pipe_context *pipe)
{
   struct pipe_screen *screen = pipe->screen;
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE,
      screen->nir_options[MESA_SHADER_COMPUTE], "haiku agx present");
   b.shader->info.workgroup_size[0] = BLOCK_WIDTH;
   b.shader->info.workgroup_size[1] = BLOCK_HEIGHT;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ubos = 1;
   b.shader->info.num_ssbos = 2;
   b.shader->info.num_textures = 1;
   BITSET_SET(b.shader->info.textures_used, 0);
   BITSET_SET(b.shader->info.samplers_used, 0);
   nir_variable *params = nir_variable_create(b.shader, nir_var_mem_ubo,
      glsl_array_type(glsl_uint_type(), sizeof(struct params) / 4, 0), "params");
   params->data.driver_location = 0;
   nir_variable *front = nir_variable_create(b.shader, nir_var_mem_ssbo,
      glsl_array_type(glsl_uint_type(), 0, 4), "front");
   front->data.binding = 0;
   nir_variable *staging = nir_variable_create(b.shader, nir_var_mem_ssbo,
      glsl_array_type(glsl_uint_type(), 0, 4), "staging");
   staging->data.binding = 1;

   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *header = load_params(&b, 4, zero);
   nir_def *count = nir_channel(&b, header, 0);
   nir_def *workgroup = nir_load_workgroup_id(&b);
   nir_def *group = nir_iadd(&b,
      nir_imul(&b, nir_channel(&b, workgroup, 1), nir_channel(&b, header, 1)),
      nir_channel(&b, workgroup, 0));

   nir_push_if(&b, nir_ult(&b, group, nir_channel(&b, header, 2)));
   {
      /* The last copy whose first workgroup is not past this one. */
      nir_def *lo = zero, *hi = count;
      for (int i = 0; i < 10; i++) {  /* 2^10 > MAX_COPIES */
         nir_def *mid = nir_ushr_imm(&b, nir_iadd(&b, lo, hi), 1);
         nir_def *first = load_params(&b, 1, nir_iadd_imm(&b,
            nir_imul_imm(&b, mid, ENTRY_BYTES), HEADER_BYTES + FIRST_GROUP_OFFSET));
         nir_def *take = nir_uge(&b, group, first);
         lo = nir_bcsel(&b, take, mid, lo);
         hi = nir_bcsel(&b, take, hi, mid);
      }
      nir_def *entry = nir_iadd_imm(&b, nir_imul_imm(&b, lo, ENTRY_BYTES),
                                    HEADER_BYTES);
      nir_def *e0 = load_params(&b, 4, entry);
      nir_def *e1 = load_params(&b, 4, nir_iadd_imm(&b, entry, 16));
      nir_def *e2 = load_params(&b, 4, nir_iadd_imm(&b, entry, 32));
      nir_def *width = nir_channel(&b, e0, 0);
      nir_def *height = nir_channel(&b, e0, 1);
      nir_def *groups_x = nir_channel(&b, e1, 2);
      nir_def *local = nir_isub(&b, group, nir_channel(&b, e1, 3));
      nir_def *block_x = nir_umod(&b, local, groups_x);
      nir_def *block_y = nir_udiv(&b, local, groups_x);
      nir_def *lid = nir_load_local_invocation_id(&b);
      nir_def *x = nir_iadd(&b, nir_imul_imm(&b, block_x, GROUP_PIXELS),
                            nir_imul_imm(&b, nir_channel(&b, lid, 0),
                                         PIXELS_PER_INVOCATION));
      nir_def *y = nir_iadd(&b, nir_imul_imm(&b, block_y, BLOCK_HEIGHT),
                            nir_channel(&b, lid, 1));

      nir_push_if(&b, nir_iand(&b, nir_ult(&b, x, width), nir_ult(&b, y, height)));
      {
         nir_def *last = nir_iadd_imm(&b, width, -1);
         nir_def *v = nir_ffma(&b, nir_u2f32(&b, y), nir_channel(&b, e2, 3),
                               nir_channel(&b, e2, 1));
         nir_def *rgb30 = nir_ieq_imm(&b, nir_channel(&b, e1, 1), FORMAT_RGB30);
         nir_def *pixels[PIXELS_PER_INVOCATION];
         for (int k = 0; k < PIXELS_PER_INVOCATION; k++) {
            /* past the copy's end: fetched in it, never stored */
            nir_def *column = nir_umin(&b, nir_iadd_imm(&b, x, k), last);
            nir_def *u = nir_ffma(&b, nir_u2f32(&b, column),
                                  nir_channel(&b, e2, 2), nir_channel(&b, e2, 0));
            nir_def *texel = nir_txl(&b, nir_vec2(&b, u, v), nir_imm_float(&b, 0),
                                     .texture_index = 0, .sampler_index = 0,
                                     .dim = GLSL_SAMPLER_DIM_2D,
                                     .dest_type = nir_type_float32);
            nir_def *bytes = nir_f2u32(&b, nir_fround_even(&b,
               nir_fmul_imm(&b, nir_fsat(&b, texel), 255.0)));
            nir_def *r = nir_channel(&b, bytes, 0);
            nir_def *g = nir_channel(&b, bytes, 1);
            nir_def *bl = nir_channel(&b, bytes, 2);
            /* B, G, R, A in memory (B_RGB32, opaque as app_server's) */
            nir_def *bgra = nir_ior(&b,
               nir_ior(&b, bl, nir_ishl_imm(&b, g, 8)),
               nir_ior_imm(&b, nir_ishl_imm(&b, r, 16), 0xff000000u));
            /* B_RGB30: blue, green, red, 10 bits each from bit 0 */
            nir_def *ten = nir_ior(&b,
               nir_ior(&b, ten_bits(&b, bl), nir_ishl_imm(&b, ten_bits(&b, g), 10)),
               nir_ishl_imm(&b, ten_bits(&b, r), 20));
            pixels[k] = nir_bcsel(&b, rgb30, ten, bgra);
         }
         nir_def *all = nir_vec(&b, pixels, PIXELS_PER_INVOCATION);
         nir_def *whole = nir_ult(&b, nir_iadd_imm(&b, x, PIXELS_PER_INVOCATION - 1),
                                  width);
         nir_def *start = nir_iadd(&b, nir_channel(&b, e0, 2),
            nir_iadd(&b, nir_imul(&b, y, nir_channel(&b, e0, 3)),
                     nir_imul_imm(&b, x, 4)));
         nir_push_if(&b, nir_ieq_imm(&b, nir_channel(&b, e1, 0), TARGET_FRONT));
         store_pixels(&b, 0, start, all, pixels, whole, x, width);
         nir_push_else(&b, NULL);
         store_pixels(&b, 1, start, all, pixels, whole, x, width);
         nir_pop_if(&b, NULL);
      }
      nir_pop_if(&b, NULL);
   }
   nir_pop_if(&b, NULL);

   nir_validate_shader(b.shader, "haiku agx present");
   struct pipe_compute_state cs = {
      .ir_type = PIPE_SHADER_IR_NIR,
      .prog = b.shader,
   };
   /* asahi takes the NIR and frees it */
   return pipe->create_compute_state(pipe, &cs);
}


/* A rectangle (frame buffer pixels, both edges included) clipped to
 * [x0, x1) x [y0, y1): its top left and size. */
static bool
clip_rect(const int32_t *r, int64_t x0, int64_t y0, int64_t x1, int64_t y1,
          int32_t out[4])
{
   int64_t left = MAX2((int64_t)r[0], x0);
   int64_t top = MAX2((int64_t)r[1], y0);
   int64_t right = MIN2((int64_t)r[2] + 1, x1);
   int64_t bottom = MIN2((int64_t)r[3] + 1, y1);
   if (right <= left || bottom <= top)
      return false;
   out[0] = left;
   out[1] = top;
   out[2] = right - left;
   out[3] = bottom - top;
   return true;
}


/* Where the image goes: its top left in frame buffer pixels and the size it
 * is enlarged to there. */
struct placement {
   int32_t origin_x, origin_y;
   uint32_t width, height;
};


static void
add_copy(enum copy_target target, enum copy_format format, const int32_t *c,
         const struct placement *at, uint32_t offset, uint32_t stride,
         uint32_t *total_groups)
{
   struct copy_header *header = &state.params.header;
   const uint32_t groups_x = DIV_ROUND_UP(c[2], GROUP_PIXELS);
   const uint32_t groups = groups_x * DIV_ROUND_UP(c[3], BLOCK_HEIGHT);
   state.params.copies[header->count++] = (struct copy_entry) {
      .width = c[2],
      .height = c[3],
      .offset = offset,
      .stride = stride,
      .target = target,
      .format = format,
      .groups_x = groups_x,
      .first_group = *total_groups,
      .u0 = (c[0] - at->origin_x + 0.5f) / at->width,
      .v0 = (c[1] - at->origin_y + 0.5f) / at->height,
      .du = 1.0f / at->width,
      .dv = 1.0f / at->height,
   };
   *total_groups += groups;
   if (trace_enabled())
      trace.pixels += (uint64_t)c[2] * c[3];
}


static void release_at_exit(void);


/* With the lock held: the shader, the screen, the helper thread, a slot. */
static int
begin_locked(struct st_context *st, struct pipe_resource *image,
             unsigned frames_in_flight)
{
   struct pipe_screen *screen = st->screen;
   if (state.screen != NULL && state.screen != screen)
      return -1;
   state.screen = screen;
   if (!state.thread_started) {
      atexit(release_at_exit);
      if (pthread_create(&state.thread, NULL, completion_thread, NULL) != 0)
         return -1;
      state.thread_started = true;
   }
   unsigned in_flight = frames_in_flight ? MIN2(frames_in_flight, MAX_QUEUED) : 2;
   while (state.submitted - state.finished >= in_flight
          || state.queue_count == MAX_QUEUED)
      pthread_cond_wait(&state.changed, &state.lock);
   return 0;
}


/* With the lock held, the copies in state.params: one dispatch from image
 * with the filter, a flush, and the queue entry for the helper. */
static int
dispatch_locked(struct st_context *st, struct pipe_resource *image, bool filter,
                struct pipe_resource *staging, struct completion *entry)
{
   struct pipe_context *pipe = st->pipe;
   uint32_t total_groups = state.params.header.total_groups;
   const uint32_t grid_x = MIN2(total_groups, MAX_GRID_X);
   const uint32_t grid_y = DIV_ROUND_UP(total_groups, grid_x);
   state.params.header.grid_x = grid_x;

   if (state.shader == NULL || state.shader_pipe != pipe) {
      /* A shader of a context that may be gone stays behind. */
      state.shader = create_shader(pipe);
      state.shader_pipe = pipe;
      if (state.shader == NULL)
         return -1;
   }

   bigtime_t start = system_time();
   struct cso_context *cso = st->cso_context;
   cso_save_compute_state(cso, CSO_BIT_COMPUTE_SHADER | CSO_BIT_COMPUTE_SAMPLERS);
   cso_set_compute_shader_handle(cso, state.shader);

   struct pipe_sampler_view templ;
   u_sampler_view_default_template(&templ, image, util_format_linear(image->format));
   struct pipe_sampler_view *view = pipe->create_sampler_view(pipe, image, &templ);
   if (view == NULL) {
      cso_restore_compute_state(cso);
      return -1;
   }
   pipe->set_sampler_views(pipe, MESA_SHADER_COMPUTE, 0, 1, 0, &view);
   const enum pipe_tex_filter tex_filter =
      filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
   struct pipe_sampler_state sampler = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .min_img_filter = tex_filter,
      .mag_img_filter = tex_filter,
      .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
   };
   const struct pipe_sampler_state *samplers[1] = { &sampler };
   cso_set_samplers(cso, MESA_SHADER_COMPUTE, 1, samplers);

   const unsigned params_bytes = HEADER_BYTES + state.params.header.count * ENTRY_BYTES;
   struct pipe_constant_buffer cb = {
      .buffer_size = params_bytes,
      .user_buffer = &state.params,
   };
   pipe->set_constant_buffer(pipe, MESA_SHADER_COMPUTE, 0, &cb);

   /* A copy into one target only still has both bound. */
   struct pipe_resource *second = staging != NULL ? staging : state.front;
   struct pipe_shader_buffer buffers[2] = {
      { .buffer = state.front, .buffer_size = state.front->width0 },
      { .buffer = second, .buffer_size = second->width0 },
   };
   pipe->set_shader_buffers(pipe, MESA_SHADER_COMPUTE, 0, 2, buffers,
                            staging != NULL ? 0x3 : 0x1);

   struct pipe_grid_info info = {
      .block = { BLOCK_WIDTH, BLOCK_HEIGHT, 1 },
      .grid = { grid_x, grid_y, 1 },
   };
   pipe->launch_grid(pipe, &info);

   pipe->sampler_view_release(pipe, view);
   cso_restore_compute_state(cso);
   /* Unbound by hand: st/mesa would not, if its own shader does not use
    * them. */
   pipe->set_sampler_views(pipe, MESA_SHADER_COMPUTE, 0, 0,
                           MAX2(st->state.num_sampler_views[MESA_SHADER_COMPUTE], 1),
                           NULL);
   st->state.num_sampler_views[MESA_SHADER_COMPUTE] = 0;
   pipe->set_shader_buffers(pipe, MESA_SHADER_COMPUTE, 0, 2, NULL, 0);
   pipe->set_constant_buffer(pipe, MESA_SHADER_COMPUTE, 0, NULL);
   ST_SET_STATE4(st->ctx->NewDriverState, ST_NEW_CS_CONSTANTS,
                 ST_NEW_CS_SSBOS, ST_NEW_CS_SAMPLER_VIEWS,
                 ST_NEW_CS_SAMPLERS);
   ST_SET_STATE(st->ctx->NewDriverState, ST_NEW_CS_UBOS);

   entry->fence = NULL;
   pipe->flush(pipe, &entry->fence, 0);
   entry->submitted = system_time();
   trace_add(&trace.dispatch, entry->submitted - start);
   state.queue_count++;
   state.submitted++;
   pthread_cond_broadcast(&state.changed);
   return 0;
}


/* Any four-channel colour image the shader can sample as floats. */
static bool
image_takes(const struct pipe_resource *image)
{
   return (image->target == PIPE_TEXTURE_2D || image->target == PIPE_TEXTURE_RECT)
      && image->nr_samples <= 1 && !util_format_is_compressed(image->format)
      && !util_format_is_pure_integer(image->format)
      && !util_format_is_depth_or_stencil(image->format)
      && image->width0 > 0 && image->height0 > 0;
}


int
haiku_agx_present(struct st_context *st, struct pipe_resource *image,
                  const struct summit_haiku_present *p)
{
   if (image == NULL || p == NULL || p->version < 1 || p->version > 2
       || (p->version >= 2 && p->flags != 0)
       || (p->rect_count > 0 && p->rects == NULL))
      return -1;
   if (!haiku_agx_present_has_screen(st->screen))
      return -10;
   if (!image_takes(image))
      return -2;

   pthread_mutex_lock(&state.lock);
   int result = begin_locked(st, image, p->frames_in_flight);
   if (result != 0) {
      pthread_mutex_unlock(&state.lock);
      return result;
   }

   bool has_front = false, has_back = false;
   if (p->front_bytes_per_row != 0) {
      has_front = acquire_front(p->front_bytes_per_row);
      if (!has_front)
         result = -3;
   }
   if (result == 0 && p->back_bits != NULL) {
      if (p->back_width == 0 || p->back_height == 0
          || p->back_bytes_per_row < p->back_width * 4)
         result = -4;
      else
         has_back = true;
   }
   /* the dispatch binds the frame buffer whatever it copies into */
   if (result == 0 && has_back && !has_front && !acquire_front(0))
      result = -3;
   if (result != 0 || (!has_front && !has_back) || p->rect_count == 0) {
      pthread_mutex_unlock(&state.lock);
      if (result == 0 && p->completed != NULL)
         p->completed(p->cookie);
      return result;
   }

   const unsigned tail = (state.queue_head + state.queue_count) % MAX_QUEUED;
   struct completion *entry = &state.queue[tail];
   entry->back_count = 0;
   entry->back_bits = NULL;
   entry->staging = NULL;
   state.params.header = (struct copy_header) { 0 };
   uint32_t total_groups = 0;
   const struct placement at = {
      .origin_x = p->origin_x, .origin_y = p->origin_y,
      .width = image->width0, .height = image->height0,
   };
   const struct apple_agx_haiku_frame_buffer *fb = &state.front_info;
   const enum copy_format front_format =
      fb->depth == 30 ? FORMAT_RGB30 : FORMAT_BGRA8888;

   /* app_server's copy: the rectangles one after the other in the slot's
    * staging buffer */
   int32_t back_rects[MAX_RECTS][4];
   unsigned back_count = 0;
   uint64_t staging_bytes = 0;
   for (uint32_t i = 0; has_back && i < p->rect_count && i < MAX_RECTS; i++) {
      int32_t *c = back_rects[back_count];
      if (clip_rect(p->rects + i * 4, MAX2(at.origin_x, 0), MAX2(at.origin_y, 0),
                    MIN2((int64_t)at.origin_x + at.width, (int64_t)p->back_width),
                    MIN2((int64_t)at.origin_y + at.height, (int64_t)p->back_height),
                    c)) {
         staging_bytes += (uint64_t)c[2] * c[3] * 4;
         back_count++;
      }
   }
   if (back_count != 0
       && (staging_bytes >= (1ull << 31) || !acquire_staging(tail, staging_bytes))) {
      pthread_mutex_unlock(&state.lock);
      return -4;
   }

   for (uint32_t i = 0; has_front && i < p->rect_count && i < MAX_RECTS; i++) {
      int32_t c[4];
      if (clip_rect(p->rects + i * 4, MAX2(at.origin_x, 0), MAX2(at.origin_y, 0),
                    MIN2((int64_t)at.origin_x + at.width, (int64_t)fb->width),
                    MIN2((int64_t)at.origin_y + at.height, (int64_t)fb->height),
                    c)) {
         add_copy(TARGET_FRONT, front_format, c, &at,
                  fb->offset + (uint32_t)c[1] * fb->bytes_per_row + (uint32_t)c[0] * 4,
                  fb->bytes_per_row, &total_groups);
      }
   }
   uint32_t staging_offset = 0;
   for (unsigned i = 0; i < back_count; i++) {
      const int32_t *c = back_rects[i];
      add_copy(TARGET_STAGING, FORMAT_BGRA8888, c, &at, staging_offset,
               (uint32_t)c[2] * 4, &total_groups);
      entry->back[i] = (struct back_copy) {
         .source = staging_offset,
         .destination = (uint32_t)c[1] * p->back_bytes_per_row + (uint32_t)c[0] * 4,
         .bytes = (uint32_t)c[2] * 4,
         .rows = (uint32_t)c[3],
         .destination_stride = p->back_bytes_per_row,
      };
      staging_offset += (uint32_t)c[2] * c[3] * 4;
   }
   if (state.params.header.count == 0) {
      pthread_mutex_unlock(&state.lock);
      return -5;
   }
   state.params.header.total_groups = total_groups;
   if (back_count != 0) {
      entry->back_count = back_count;
      entry->back_bits = (uint8_t *)p->back_bits;
      entry->staging = state.staging[tail].map;
   }
   entry->completed = p->completed;
   entry->cookie = p->cookie;
   result = dispatch_locked(st, image, false,
                            back_count != 0 ? state.staging[tail].buffer : NULL,
                            entry);
   pthread_mutex_unlock(&state.lock);
   return result;
}


int
haiku_agx_present_view(struct st_context *st, struct pipe_resource *image,
                       const struct haiku_glview_target *t,
                       void (*completed)(void *cookie), void *cookie,
                       struct pipe_fence_handle **fence)
{
   if (image == NULL || t == NULL || t->rect_count == 0
       || t->rect_count > HAIKU_GLVIEW_MAX_RECTS
       || t->dest_width == 0 || t->dest_height == 0)
      return -1;
   if (!haiku_agx_present_has_screen(st->screen))
      return -10;
   if (!image_takes(image))
      return -2;

   pthread_mutex_lock(&state.lock);
   int result = begin_locked(st, image, 2);
   if (result == 0 && !acquire_front(t->front_bytes_per_row))
      result = -3;
   if (result != 0) {
      pthread_mutex_unlock(&state.lock);
      return result;
   }

   const unsigned tail = (state.queue_head + state.queue_count) % MAX_QUEUED;
   struct completion *entry = &state.queue[tail];
   entry->back_count = 0;
   entry->back_bits = NULL;
   entry->staging = NULL;
   state.params.header = (struct copy_header) { 0 };
   uint32_t total_groups = 0;
   const struct placement at = {
      .origin_x = t->origin_x, .origin_y = t->origin_y,
      .width = t->dest_width, .height = t->dest_height,
   };
   const struct apple_agx_haiku_frame_buffer *fb = &state.front_info;
   const enum copy_format front_format =
      fb->depth == 30 ? FORMAT_RGB30 : FORMAT_BGRA8888;
   for (uint32_t i = 0; i < t->rect_count; i++) {
      int32_t c[4];
      if (clip_rect(t->rects + i * 4, MAX2(at.origin_x, 0), MAX2(at.origin_y, 0),
                    MIN2((int64_t)at.origin_x + at.width, (int64_t)fb->width),
                    MIN2((int64_t)at.origin_y + at.height, (int64_t)fb->height),
                    c)) {
         add_copy(TARGET_FRONT, front_format, c, &at,
                  fb->offset + (uint32_t)c[1] * fb->bytes_per_row + (uint32_t)c[0] * 4,
                  fb->bytes_per_row, &total_groups);
      }
   }
   if (state.params.header.count == 0) {
      pthread_mutex_unlock(&state.lock);
      return -5;
   }
   state.params.header.total_groups = total_groups;
   entry->completed = completed;
   entry->cookie = cookie;
   result = dispatch_locked(st, image, t->filter != 0, NULL, entry);
   if (result == 0 && fence != NULL)
      st->screen->fence_reference(st->screen, fence, entry->fence);
   pthread_mutex_unlock(&state.lock);
   return result;
}


void
haiku_agx_present_wait_idle(void)
{
   pthread_mutex_lock(&state.lock);
   wait_idle_locked();
   pthread_mutex_unlock(&state.lock);
}


void
haiku_agx_present_release(struct pipe_screen *screen)
{
   pthread_mutex_lock(&state.lock);
   if (state.screen != NULL && (screen == NULL || state.screen == screen)) {
      drop_staging();
      drop_front();
      if (screen != NULL) {
         state.screen = NULL;
         state.shader = NULL;
         state.shader_pipe = NULL;
      }
   }
   if (screen != NULL) {
      for (unsigned i = 0; i < MAX_SCREENS; i++) {
         if (state.screens[i] == screen)
            state.screens[i] = NULL;
      }
   }
   pthread_mutex_unlock(&state.lock);
}


static void
release_at_exit(void)
{
   haiku_agx_present_release(NULL);
}
