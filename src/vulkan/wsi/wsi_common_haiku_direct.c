/*
 * Copyright 2026, air/OS. SPDX-License-Identifier: MIT
 *
 * Vulkan windows straight into the screen on Haiku (air/OS): the Vulkan
 * counterpart of the EGL driver's presents into the screen
 * (egl_haiku_agx_present.c).
 *
 * A Vulkan window on Haiku is a surface of the in-process Wayland server
 * (wayland-server-inproc.so): its frames are blitted by the GPU into host
 * memory, which the server draws into its window (app_server then copies it
 * into its copy of the screen and from there into the frame buffer). Where
 * the driver can write the frame buffer (wsi_device::haiku_frame_buffer_memory:
 * honeykrisp on the M1's apple_agx, which hands the boot frame buffer out as
 * a buffer object) and the server's window is a direct one
 * (haiku_wl_direct.h), each present also has the GPU copy the frame into the
 * visible parts of the window on the screen, in the same submission as the
 * blit: one compute dispatch, pixel by pixel in the frame buffer's format
 * (B_RGB30 on the iMac: each 8-bit channel made 10 bits as app_server does),
 * enlarged on the way where the desktop is drawn at a higher density
 * (nearest at whole scales, filtered otherwise). Outside the rectangles the
 * frame buffer holds other windows, so nothing is written there. The server
 * then does not draw that frame again; its buffer (the blit's, which it
 * reads without a copy: haiku_shm_area_v1) is drawn when the window system
 * asks, as for an uncovered window.
 *
 * The server holds the window where it is from target() to presented(), and
 * keeps the window system from changing it until completed(), which follows
 * the wait for the submission's fence that a CPU image's present makes
 * anyway (wsi_common_queue_present()).
 *
 * MESA_VK_WSI_HAIKU_DIRECT=0 turns it off; MESA_VK_WSI_HAIKU_DIRECT_TRACE=1
 * says why frames do not go into the screen and counts those that do.
 */

#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <OS.h>

#include "compiler/nir/nir_builder.h"
#include "util/macros.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_device.h"
#include "vk_util.h"
#include "wsi_common_private.h"

#include "haiku_wl_direct.h"

#define BLOCK_WIDTH 16
#define BLOCK_HEIGHT 4
#define PIXELS_PER_INVOCATION 4
#define GROUP_PIXELS (BLOCK_WIDTH * PIXELS_PER_INVOCATION)
#define MAX_GRID_X 32768
#define MAX_COPIES HAIKU_WL_DIRECT_MAX_RECTS
#define PARAMS_SLOT_BYTES 4096
/* the dispatch's size (VkDispatchIndirectCommand), at the end of a slot: the
 * command buffers are recorded once and only the parameters change */
#define INDIRECT_OFFSET (PARAMS_SLOT_BYTES - 16)

enum copy_format { FORMAT_BGRA8888 = 0, FORMAT_RGB30 = 1 };

/* The dispatch's parameters, in a host-visible buffer read by address: a
 * header, then the copies in the order of their first workgroups. Each
 * workgroup copies GROUP_PIXELS x BLOCK_HEIGHT pixels of one copy. Pixel
 * (x, y) of a copy is the source's at (u0 + x du, v0 + y dv) (in source
 * pixels, centres at i + 0.5), stored at offset + y stride + 4 x of the frame
 * buffer. */
struct copy_header {
   uint32_t count, grid_x, total_groups, src_stride;
   uint32_t src_width, src_height, format, filter;
};

struct copy_entry {
   uint32_t width, height, offset, stride;
   uint32_t groups_x, first_group, pad0, pad1;
   float u0, v0, du, dv;
};

#define HEADER_BYTES ((int)sizeof(struct copy_header))
#define ENTRY_BYTES ((int)sizeof(struct copy_entry))
#define FIRST_GROUP_OFFSET 20

static_assert(sizeof(struct copy_header) == 32, "two vec4 of header");
static_assert(sizeof(struct copy_entry) == 48, "three vec4 a copy");
static_assert(offsetof(struct copy_entry, first_group) == FIRST_GROUP_OFFSET,
              "the binary search's field");
static_assert(HEADER_BYTES + MAX_COPIES * ENTRY_BYTES <= INDIRECT_OFFSET,
              "the copies fit a slot");

/* push constants: where the parameters, the frame and the screen are */
struct push {
   uint64_t params, source, front;
};

struct direct_image {
   VkCommandBuffer cmd;
   bool recorded;
   VkBuffer source;
   VkDeviceAddress source_address;
};

struct wsi_haiku_direct {
   const struct wsi_device *wsi;
   const struct wsi_image_info *image_info;
   VkDevice device;
   const VkAllocationCallbacks *alloc;
   const struct haiku_wl_direct_api *api;

   void *wl_display;
   uint32_t surface_id;
   void *handle;
   bigtime_t attach_tried;

   uint32_t width, height, row_pitch;

   VkPipelineLayout layout;
   VkPipeline pipeline;

   /* the frame buffer as device memory */
   struct wsi_haiku_frame_buffer front;
   VkDeviceMemory front_memory;
   VkBuffer front_buffer;
   VkDeviceAddress front_address;
   bigtime_t front_refused_at;

   /* one parameter slot per image */
   VkDeviceMemory params_memory;
   VkBuffer params_buffer;
   VkDeviceAddress params_address;
   uint8_t *params_map;

   VkCommandPool pool;
   uint32_t pool_family;

   uint32_t image_count;
   struct direct_image *images;

   /* a present between begin and submitted (the window held), a copy
    * between submitted and done */
   bool held;
   bool copy_pending;

   uint64_t presented, not_presented;
};


static bool
trace_enabled(void)
{
   static int enabled = -1;
   if (enabled < 0) {
      const char *value = getenv("MESA_VK_WSI_HAIKU_DIRECT_TRACE");
      enabled = value != NULL && strcmp(value, "0") != 0;
   }
   return enabled;
}


/* The in-process server's interface, if the server is the one this
 * program's libwayland-client talks to. */
static const struct haiku_wl_direct_api *
server_api(void)
{
   static int tried = 0;
   static const struct haiku_wl_direct_api *api = NULL;
   if (!tried) {
      tried = 1;
      void *server = dlopen("wayland-server-inproc.so", RTLD_LAZY | RTLD_LOCAL);
      if (server != NULL) {
         const struct haiku_wl_direct_api *(*get)(void) =
            (const struct haiku_wl_direct_api *(*)(void))
               dlsym(server, "haiku_wl_direct_api");
         if (get != NULL)
            api = get();
         if (api != NULL && api->version < 1)
            api = NULL;
         /* the server stays loaded for the team's life anyway */
      }
   }
   return api;
}


static nir_def *
load_params(nir_builder *b, nir_def *params, unsigned components,
            nir_def *offset)
{
   return nir_build_load_global(b, components, 32,
                                nir_iadd(b, params, nir_u2u64(b, offset)),
                                .align_mul = 4);
}


/* 8 bits of a channel (0 to 255) as app_server makes 10 bits of them
 * (HWInterface::_CopyToFront(): value * 1023 / 255). */
static nir_def *
ten_bits(nir_builder *b, nir_def *byte)
{
   return nir_udiv_imm(b, nir_imul_imm(b, byte, 1023), 255);
}


/* The source pixel (B, G, R, A bytes from bit 0) at integer column/row. */
static nir_def *
load_source(nir_builder *b, nir_def *source, nir_def *stride, nir_def *x,
            nir_def *y)
{
   nir_def *offset = nir_iadd(b, nir_imul(b, y, stride), nir_imul_imm(b, x, 4));
   return nir_build_load_global(b, 1, 32,
                                nir_iadd(b, source, nir_u2u64(b, offset)),
                                .align_mul = 4);
}


static nir_def *
clamp_index(nir_builder *b, nir_def *i, nir_def *last)
{
   return nir_imin(b, nir_imax(b, i, nir_imm_int(b, 0)), last);
}


/* The source's colour at (sx, sy), nearest or filtered (bilinear). */
static nir_def *
fetch(nir_builder *b, nir_def *source, nir_def *stride, nir_def *last_x,
      nir_def *last_y, nir_def *filter, nir_def *sx, nir_def *sy)
{
   nir_def *nearest, *filtered;
   nir_push_if(b, nir_ieq_imm(b, filter, 0));
   {
      nir_def *x = clamp_index(b, nir_f2i32(b, nir_ffloor(b, sx)), last_x);
      nir_def *y = clamp_index(b, nir_f2i32(b, nir_ffloor(b, sy)), last_y);
      nearest = load_source(b, source, stride, x, y);
   }
   nir_push_else(b, NULL);
   {
      nir_def *tx = nir_fadd_imm(b, sx, -0.5f);
      nir_def *ty = nir_fadd_imm(b, sy, -0.5f);
      nir_def *fx0 = nir_ffloor(b, tx), *fy0 = nir_ffloor(b, ty);
      nir_def *wx = nir_fsub(b, tx, fx0), *wy = nir_fsub(b, ty, fy0);
      nir_def *x0 = nir_f2i32(b, fx0), *y0 = nir_f2i32(b, fy0);
      nir_def *x1 = clamp_index(b, nir_iadd_imm(b, x0, 1), last_x);
      nir_def *y1 = clamp_index(b, nir_iadd_imm(b, y0, 1), last_y);
      x0 = clamp_index(b, x0, last_x);
      y0 = clamp_index(b, y0, last_y);
      nir_def *p00 = nir_unpack_unorm_4x8(b, load_source(b, source, stride, x0, y0));
      nir_def *p10 = nir_unpack_unorm_4x8(b, load_source(b, source, stride, x1, y0));
      nir_def *p01 = nir_unpack_unorm_4x8(b, load_source(b, source, stride, x0, y1));
      nir_def *p11 = nir_unpack_unorm_4x8(b, load_source(b, source, stride, x1, y1));
      wx = nir_replicate(b, wx, 4);
      wy = nir_replicate(b, wy, 4);
      nir_def *top = nir_flrp(b, p00, p10, wx);
      nir_def *bottom = nir_flrp(b, p01, p11, wx);
      filtered = nir_pack_unorm_4x8(b, nir_flrp(b, top, bottom, wy));
   }
   nir_pop_if(b, NULL);
   return nir_if_phi(b, nearest, filtered);
}


/* One workgroup a GROUP_PIXELS x BLOCK_HEIGHT block of one copy: the copy is
 * found by a binary search of the copies' first workgroups. */
static nir_shader *
build_shader(void)
{
   nir_builder builder = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE, NULL, "wsi haiku direct present");
   nir_builder *b = &builder;
   b->shader->info.workgroup_size[0] = BLOCK_WIDTH;
   b->shader->info.workgroup_size[1] = BLOCK_HEIGHT;
   b->shader->info.workgroup_size[2] = 1;

   nir_def *params = nir_load_push_constant(b, 1, 64,
      nir_imm_int(b, offsetof(struct push, params)));
   nir_def *source = nir_load_push_constant(b, 1, 64,
      nir_imm_int(b, offsetof(struct push, source)));
   nir_def *front = nir_load_push_constant(b, 1, 64,
      nir_imm_int(b, offsetof(struct push, front)));

   nir_def *zero = nir_imm_int(b, 0);
   nir_def *header0 = load_params(b, params, 4, zero);
   nir_def *header1 = load_params(b, params, 4, nir_imm_int(b, 16));
   nir_def *count = nir_channel(b, header0, 0);
   nir_def *stride = nir_channel(b, header0, 3);
   nir_def *last_x = nir_iadd_imm(b, nir_channel(b, header1, 0), -1);
   nir_def *last_y = nir_iadd_imm(b, nir_channel(b, header1, 1), -1);
   nir_def *rgb30 = nir_ieq_imm(b, nir_channel(b, header1, 2), FORMAT_RGB30);
   nir_def *filter = nir_channel(b, header1, 3);
   nir_def *workgroup = nir_load_workgroup_id(b);
   nir_def *group = nir_iadd(b,
      nir_imul(b, nir_channel(b, workgroup, 1), nir_channel(b, header0, 1)),
      nir_channel(b, workgroup, 0));

   nir_push_if(b, nir_ult(b, group, nir_channel(b, header0, 2)));
   {
      /* The last copy whose first workgroup is not past this one. */
      nir_def *lo = zero, *hi = count;
      for (int i = 0; i < 7; i++) { /* 2^7 > MAX_COPIES */
         nir_def *mid = nir_ushr_imm(b, nir_iadd(b, lo, hi), 1);
         nir_def *first = load_params(b, params, 1, nir_iadd_imm(b,
            nir_imul_imm(b, mid, ENTRY_BYTES), HEADER_BYTES + FIRST_GROUP_OFFSET));
         nir_def *take = nir_uge(b, group, first);
         lo = nir_bcsel(b, take, mid, lo);
         hi = nir_bcsel(b, take, hi, mid);
      }
      nir_def *entry = nir_iadd_imm(b, nir_imul_imm(b, lo, ENTRY_BYTES),
                                    HEADER_BYTES);
      nir_def *e0 = load_params(b, params, 4, entry);
      nir_def *e1 = load_params(b, params, 4, nir_iadd_imm(b, entry, 16));
      nir_def *e2 = load_params(b, params, 4, nir_iadd_imm(b, entry, 32));
      nir_def *width = nir_channel(b, e0, 0);
      nir_def *height = nir_channel(b, e0, 1);
      nir_def *groups_x = nir_channel(b, e1, 0);
      nir_def *local = nir_isub(b, group, nir_channel(b, e1, 1));
      nir_def *block_x = nir_umod(b, local, groups_x);
      nir_def *block_y = nir_udiv(b, local, groups_x);
      nir_def *lid = nir_load_local_invocation_id(b);
      nir_def *x = nir_iadd(b, nir_imul_imm(b, block_x, GROUP_PIXELS),
                            nir_imul_imm(b, nir_channel(b, lid, 0),
                                         PIXELS_PER_INVOCATION));
      nir_def *y = nir_iadd(b, nir_imul_imm(b, block_y, BLOCK_HEIGHT),
                            nir_channel(b, lid, 1));

      nir_push_if(b, nir_iand(b, nir_ult(b, x, width), nir_ult(b, y, height)));
      {
         nir_def *last = nir_iadd_imm(b, width, -1);
         nir_def *sy = nir_ffma(b, nir_u2f32(b, y), nir_channel(b, e2, 3),
                                nir_channel(b, e2, 1));
         nir_def *pixels[PIXELS_PER_INVOCATION];
         for (int k = 0; k < PIXELS_PER_INVOCATION; k++) {
            /* past the copy's end: fetched in it, never stored */
            nir_def *column = nir_umin(b, nir_iadd_imm(b, x, k), last);
            nir_def *sx = nir_ffma(b, nir_u2f32(b, column),
                                   nir_channel(b, e2, 2), nir_channel(b, e2, 0));
            nir_def *pixel = fetch(b, source, stride, last_x, last_y, filter,
                                   sx, sy);
            nir_def *bl = nir_iand_imm(b, pixel, 0xff);
            nir_def *g = nir_iand_imm(b, nir_ushr_imm(b, pixel, 8), 0xff);
            nir_def *r = nir_iand_imm(b, nir_ushr_imm(b, pixel, 16), 0xff);
            /* B, G, R, A in memory (B_RGB32, opaque as app_server's) */
            nir_def *bgra = nir_ior_imm(b, pixel, 0xff000000u);
            /* B_RGB30: blue, green, red, 10 bits each from bit 0 */
            nir_def *ten = nir_ior(b,
               nir_ior(b, ten_bits(b, bl), nir_ishl_imm(b, ten_bits(b, g), 10)),
               nir_ishl_imm(b, ten_bits(b, r), 20));
            pixels[k] = nir_bcsel(b, rgb30, ten, bgra);
         }
         nir_def *start = nir_iadd(b, nir_channel(b, e0, 2),
            nir_iadd(b, nir_imul(b, y, nir_channel(b, e0, 3)),
                     nir_imul_imm(b, x, 4)));
         nir_def *address = nir_iadd(b, front, nir_u2u64(b, start));
         nir_def *whole = nir_ult(b, nir_iadd_imm(b, x, PIXELS_PER_INVOCATION - 1),
                                  width);
         nir_push_if(b, whole);
         nir_build_store_global(b, nir_vec(b, pixels, PIXELS_PER_INVOCATION),
                                address, .align_mul = 4,
                                .write_mask = (1 << PIXELS_PER_INVOCATION) - 1);
         nir_push_else(b, NULL);
         for (int k = 0; k < PIXELS_PER_INVOCATION - 1; k++) {
            nir_push_if(b, nir_ult(b, nir_iadd_imm(b, x, k), width));
            nir_build_store_global(b, pixels[k], nir_iadd_imm(b, address, 4 * k),
                                   .align_mul = 4, .write_mask = 0x1);
            nir_pop_if(b, NULL);
         }
         nir_pop_if(b, NULL);
      }
      nir_pop_if(b, NULL);
   }
   nir_pop_if(b, NULL);

   return b->shader;
}


static int32_t
find_memory_type(const struct wsi_device *wsi, uint32_t type_bits,
                 VkMemoryPropertyFlags flags)
{
   for (uint32_t i = 0; i < wsi->memory_props.memoryTypeCount; i++) {
      if ((type_bits & (1u << i)) &&
          (wsi->memory_props.memoryTypes[i].propertyFlags & flags) == flags)
         return i;
   }
   return -1;
}


static VkResult
create_pipeline(struct wsi_haiku_direct *direct)
{
   const struct wsi_device *wsi = direct->wsi;
   const VkPushConstantRange range = {
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      .offset = 0,
      .size = sizeof(struct push),
   };
   const VkPipelineLayoutCreateInfo layout_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &range,
   };
   VkResult result = wsi->CreatePipelineLayout(direct->device, &layout_info,
                                               direct->alloc, &direct->layout);
   if (result != VK_SUCCESS)
      return result;

   const VkPipelineShaderStageNirCreateInfoMESA nir_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA,
      .nir = build_shader(),
   };
   const VkComputePipelineCreateInfo pipeline_info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .pNext = &nir_info,
         .stage = VK_SHADER_STAGE_COMPUTE_BIT,
         .pName = "main",
      },
      .layout = direct->layout,
   };
   result = wsi->CreateComputePipelines(direct->device, VK_NULL_HANDLE, 1,
                                        &pipeline_info, direct->alloc,
                                        &direct->pipeline);
   ralloc_free(nir_info.nir);
   return result;
}


/* A buffer over memory (from offset 0), read or written by address. */
static VkResult
create_address_buffer(struct wsi_haiku_direct *direct, VkDeviceMemory memory,
                      VkDeviceSize size, VkBuffer *buffer,
                      VkDeviceAddress *address)
{
   const struct wsi_device *wsi = direct->wsi;
   const VkBufferCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
               VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   VkResult result = wsi->CreateBuffer(direct->device, &info, direct->alloc,
                                       buffer);
   if (result != VK_SUCCESS)
      return result;
   result = wsi->BindBufferMemory(direct->device, *buffer, memory, 0);
   if (result != VK_SUCCESS) {
      wsi->DestroyBuffer(direct->device, *buffer, direct->alloc);
      *buffer = VK_NULL_HANDLE;
      return result;
   }
   const VkBufferDeviceAddressInfo address_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
      .buffer = *buffer,
   };
   *address = wsi->GetBufferDeviceAddress(direct->device, &address_info);
   return VK_SUCCESS;
}


static VkResult
create_params(struct wsi_haiku_direct *direct)
{
   const struct wsi_device *wsi = direct->wsi;
   const VkDeviceSize size = (VkDeviceSize)direct->image_count * PARAMS_SLOT_BYTES;
   const int32_t type = find_memory_type(wsi, ~0u,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   if (type < 0)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   const VkMemoryAllocateFlagsInfo flags_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
      .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
   };
   const VkMemoryAllocateInfo info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &flags_info,
      .allocationSize = size,
      .memoryTypeIndex = type,
   };
   VkResult result = wsi->AllocateMemory(direct->device, &info, direct->alloc,
                                         &direct->params_memory);
   if (result != VK_SUCCESS)
      return result;
   result = wsi->MapMemory(direct->device, direct->params_memory, 0,
                           VK_WHOLE_SIZE, 0, (void **)&direct->params_map);
   if (result != VK_SUCCESS)
      return result;
   return create_address_buffer(direct, direct->params_memory, size,
                                &direct->params_buffer,
                                &direct->params_address);
}


VkResult
wsi_haiku_direct_create(struct wsi_swapchain *chain, void *wl_display,
                        uint32_t surface_id, uint32_t width, uint32_t height,
                        uint32_t row_pitch, struct wsi_haiku_direct **out)
{
   const struct wsi_device *wsi = chain->wsi;
   *out = NULL;

   const char *setting = getenv("MESA_VK_WSI_HAIKU_DIRECT");
   if (wsi->haiku_frame_buffer_memory == NULL
       || (setting != NULL && strcmp(setting, "0") == 0))
      return VK_SUCCESS;
   const struct haiku_wl_direct_api *api = server_api();
   if (api == NULL)
      return VK_SUCCESS;

   struct wsi_haiku_direct *direct =
      vk_zalloc(&chain->alloc, sizeof(*direct), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (direct == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   direct->wsi = wsi;
   direct->image_info = &chain->image_info;
   direct->device = chain->device;
   direct->alloc = &chain->alloc;
   direct->api = api;
   direct->wl_display = wl_display;
   direct->surface_id = surface_id;
   direct->width = width;
   direct->height = height;
   direct->row_pitch = row_pitch;
   direct->image_count = chain->image_count;
   direct->pool_family = UINT32_MAX;
   direct->images = vk_zalloc(&chain->alloc,
                              sizeof(*direct->images) * chain->image_count, 8,
                              VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

   VkResult result = direct->images != NULL ? VK_SUCCESS
                                            : VK_ERROR_OUT_OF_HOST_MEMORY;
   if (result == VK_SUCCESS)
      result = create_pipeline(direct);
   if (result == VK_SUCCESS)
      result = create_params(direct);
   if (result != VK_SUCCESS) {
      /* not into the screen, the ordinary way */
      if (trace_enabled())
         fprintf(stderr, "wsi haiku direct: not set up (%d)\n", result);
      wsi_haiku_direct_destroy(direct);
      return VK_SUCCESS;
   }
   *out = direct;
   return VK_SUCCESS;
}


static void
drop_front(struct wsi_haiku_direct *direct)
{
   const struct wsi_device *wsi = direct->wsi;
   if (direct->front_buffer != VK_NULL_HANDLE)
      wsi->DestroyBuffer(direct->device, direct->front_buffer, direct->alloc);
   if (direct->front_memory != VK_NULL_HANDLE)
      wsi->FreeMemory(direct->device, direct->front_memory, direct->alloc);
   direct->front_buffer = VK_NULL_HANDLE;
   direct->front_memory = VK_NULL_HANDLE;
   direct->front_address = 0;
}


void
wsi_haiku_direct_destroy(struct wsi_haiku_direct *direct)
{
   if (direct == NULL)
      return;
   const struct wsi_device *wsi = direct->wsi;

   /* the swapchain waited for its presents' fences before this */
   if (direct->handle != NULL)
      direct->api->detach(direct->handle);
   if (trace_enabled()) {
      fprintf(stderr, "wsi haiku direct: %" PRIu64 " frames into the screen, "
              "%" PRIu64 " not\n", direct->presented, direct->not_presented);
   }

   if (direct->images != NULL) {
      for (uint32_t i = 0; i < direct->image_count; i++) {
         if (direct->images[i].source != VK_NULL_HANDLE)
            wsi->DestroyBuffer(direct->device, direct->images[i].source,
                               direct->alloc);
      }
      vk_free(direct->alloc, direct->images);
   }
   if (direct->pool != VK_NULL_HANDLE)
      wsi->DestroyCommandPool(direct->device, direct->pool, direct->alloc);
   if (direct->params_buffer != VK_NULL_HANDLE)
      wsi->DestroyBuffer(direct->device, direct->params_buffer, direct->alloc);
   if (direct->params_memory != VK_NULL_HANDLE)
      wsi->FreeMemory(direct->device, direct->params_memory, direct->alloc);
   drop_front(direct);
   if (direct->pipeline != VK_NULL_HANDLE)
      wsi->DestroyPipeline(direct->device, direct->pipeline, direct->alloc);
   if (direct->layout != VK_NULL_HANDLE)
      wsi->DestroyPipelineLayout(direct->device, direct->layout, direct->alloc);
   vk_free(direct->alloc, direct);
}


/* The frame buffer as device memory; asking costs a round trip, so after a
 * refusal only a second later. */
static bool
acquire_front(struct wsi_haiku_direct *direct)
{
   if (direct->front_address != 0)
      return true;
   const bigtime_t now = system_time();
   if (direct->front_refused_at != 0 && now - direct->front_refused_at < 1000000)
      return false;

   const struct wsi_device *wsi = direct->wsi;
   struct wsi_haiku_frame_buffer *fb = &direct->front;
   VkResult result = wsi->haiku_frame_buffer_memory(direct->device,
                                                    direct->alloc, fb,
                                                    &direct->front_memory);
   if (result == VK_SUCCESS
       && (fb->width == 0 || fb->height == 0
           || (fb->depth != 30 && fb->depth != 32)
           || fb->bytes_per_row < fb->width * 4
           || fb->offset + (uint64_t)fb->bytes_per_row * fb->height > fb->size))
      result = VK_ERROR_FEATURE_NOT_PRESENT;
   if (result == VK_SUCCESS)
      result = create_address_buffer(direct, direct->front_memory, fb->size,
                                     &direct->front_buffer,
                                     &direct->front_address);
   if (result != VK_SUCCESS) {
      drop_front(direct);
      direct->front_refused_at = now;
      if (trace_enabled())
         fprintf(stderr, "wsi haiku direct: no frame buffer (%d)\n", result);
      return false;
   }
   direct->front_refused_at = 0;
   if (trace_enabled()) {
      fprintf(stderr, "wsi haiku direct: frame buffer %ux%u, %u bytes a row, "
              "depth %u\n", fb->width, fb->height, fb->bytes_per_row,
              fb->depth);
   }
   return true;
}


/* This image's command buffer and the buffer over its blit's memory. */
static bool
prepare_image(struct wsi_haiku_direct *direct, struct wsi_image *image,
              uint32_t image_index, uint32_t queue_family_index)
{
   const struct wsi_device *wsi = direct->wsi;
   if (direct->pool == VK_NULL_HANDLE) {
      const VkCommandPoolCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
         .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
         .queueFamilyIndex = queue_family_index,
      };
      if (wsi->CreateCommandPool(direct->device, &info, direct->alloc,
                                 &direct->pool) != VK_SUCCESS)
         return false;
      direct->pool_family = queue_family_index;
   }
   if (direct->pool_family != queue_family_index)
      return false;

   struct direct_image *di = &direct->images[image_index];
   if (di->cmd == VK_NULL_HANDLE) {
      const VkCommandBufferAllocateInfo info = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
         .commandPool = direct->pool,
         .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
         .commandBufferCount = 1,
      };
      if (wsi->AllocateCommandBuffers(direct->device, &info, &di->cmd)
          != VK_SUCCESS) {
         di->cmd = VK_NULL_HANDLE;
         return false;
      }
   }
   if (di->source == VK_NULL_HANDLE) {
      if (image->blit.memory == VK_NULL_HANDLE
          || create_address_buffer(direct, image->blit.memory,
                                   (VkDeviceSize)direct->row_pitch * direct->height,
                                   &di->source, &di->source_address)
             != VK_SUCCESS) {
         di->source = VK_NULL_HANDLE;
         return false;
      }
   }
   return true;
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


/* The copies of target into the image's parameter slot: how many
 * workgroups they take (0: nothing visible). */
static uint32_t
fill_params(struct wsi_haiku_direct *direct, uint32_t image_index,
            const struct haiku_wl_direct_target *t)
{
   const struct wsi_haiku_frame_buffer *fb = &direct->front;
   uint8_t *slot = direct->params_map + (size_t)image_index * PARAMS_SLOT_BYTES;
   struct copy_header *header = (struct copy_header *)slot;
   struct copy_entry *copies = (struct copy_entry *)(slot + HEADER_BYTES);
   const float scale_x = (float)direct->width / t->dest_width;
   const float scale_y = (float)direct->height / t->dest_height;

   uint32_t count = 0, total_groups = 0;
   for (uint32_t i = 0; i < t->rect_count && i < MAX_COPIES; i++) {
      int32_t c[4];
      if (!clip_rect(t->rects + i * 4, MAX2(t->origin_x, 0), MAX2(t->origin_y, 0),
                     MIN2((int64_t)t->origin_x + t->dest_width, (int64_t)fb->width),
                     MIN2((int64_t)t->origin_y + t->dest_height, (int64_t)fb->height),
                     c))
         continue;
      const uint32_t groups_x = DIV_ROUND_UP(c[2], GROUP_PIXELS);
      copies[count++] = (struct copy_entry) {
         .width = c[2],
         .height = c[3],
         .offset = fb->offset + (uint32_t)c[1] * fb->bytes_per_row + (uint32_t)c[0] * 4,
         .stride = fb->bytes_per_row,
         .groups_x = groups_x,
         .first_group = total_groups,
         .u0 = (c[0] - t->origin_x + 0.5f) * scale_x,
         .v0 = (c[1] - t->origin_y + 0.5f) * scale_y,
         .du = scale_x,
         .dv = scale_y,
      };
      total_groups += groups_x * DIV_ROUND_UP(c[3], BLOCK_HEIGHT);
   }
   const uint32_t grid_x = MIN2(MAX2(total_groups, 1), MAX_GRID_X);
   VkDispatchIndirectCommand *dispatch =
      (VkDispatchIndirectCommand *)(slot + INDIRECT_OFFSET);
   *dispatch = (VkDispatchIndirectCommand) {
      .x = grid_x,
      .y = DIV_ROUND_UP(MAX2(total_groups, 1), grid_x),
      .z = 1,
   };
   *header = (struct copy_header) {
      .count = count,
      .grid_x = grid_x,
      .total_groups = total_groups,
      .src_stride = direct->row_pitch,
      .src_width = direct->width,
      .src_height = direct->height,
      .format = fb->depth == 30 ? FORMAT_RGB30 : FORMAT_BGRA8888,
      .filter = t->filter != 0,
   };
   return total_groups;
}


static bool
record(struct wsi_haiku_direct *direct, struct wsi_image *image,
       uint32_t image_index, uint32_t queue_family_index,
       uint32_t total_groups)
{
   const struct wsi_device *wsi = direct->wsi;
   struct direct_image *di = &direct->images[image_index];
   VkCommandBuffer cmd = di->cmd;

   /* Recorded once: what changes from frame to frame (the copies, the
    * dispatch's size) is in the image's parameter slot. Recording anew each
    * frame cost the presenting thread 0.3 ms (honeykrisp's command buffer
    * memory). */
   if (di->recorded)
      return true;
   (void)total_groups;
   const VkCommandBufferBeginInfo begin = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
   };
   if (wsi->BeginCommandBuffer(cmd, &begin) != VK_SUCCESS)
      return false;

   /* the image into its buffer, as the blit command buffer does */
   wsi_cmd_blit_image_to_buffer(cmd, wsi, direct->image_info, image,
                                queue_family_index);

   /* the blit's writes */
   const VkMemoryBarrier before = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
   };
   wsi->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                           1, &before, 0, NULL, 0, NULL);

   wsi->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, direct->pipeline);
   const struct push push = {
      .params = direct->params_address + (VkDeviceAddress)image_index * PARAMS_SLOT_BYTES,
      .source = di->source_address,
      .front = direct->front_address,
   };
   wsi->CmdPushConstants(cmd, direct->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                         sizeof(push), &push);
   wsi->CmdDispatchIndirect(cmd, direct->params_buffer,
                            (VkDeviceSize)image_index * PARAMS_SLOT_BYTES +
                            INDIRECT_OFFSET);

   /* out of the GPU's caches before the fence signals: the display reads
    * the frame buffer */
   const VkMemoryBarrier after = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
   };
   wsi->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_HOST_BIT, 0,
                           1, &after, 0, NULL, 0, NULL);

   di->recorded = wsi->EndCommandBuffer(cmd) == VK_SUCCESS;
   return di->recorded;
}


bool
wsi_haiku_direct_begin(struct wsi_haiku_direct *direct,
                       struct wsi_image *image, uint32_t image_index,
                       uint32_t queue_family_index,
                       VkCommandBufferSubmitInfo *cmd)
{
   assert(!direct->held && image_index < direct->image_count);

   /* the server knows the surface once its requests were dispatched */
   if (direct->handle == NULL) {
      const bigtime_t now = system_time();
      if (direct->attach_tried != 0 && now - direct->attach_tried < 250000)
         return false;
      direct->attach_tried = now;
      direct->handle = direct->api->attach(direct->wl_display,
                                           direct->surface_id,
                                           HAIKU_WL_DIRECT_FORMAT_RGB30);
      if (direct->handle == NULL)
         return false;
      if (trace_enabled())
         fprintf(stderr, "wsi haiku direct: surface %u attached\n",
                 direct->surface_id);
   }
   /* Asked at every present once attached, whatever follows: the server
    * draws a commit again only after a present that did not go into the
    * screen says so (presented() or a refused target()). */
   struct haiku_wl_direct_target target;
   if (!direct->api->target(direct->handle, direct->width, direct->height,
                            &target)) {
      direct->not_presented++;
      return false;
   }
   /* the window is held from here to presented() */
   uint32_t total_groups = 0;
   if (acquire_front(direct)
       && prepare_image(direct, image, image_index, queue_family_index)
       && target.front_bytes_per_row == direct->front.bytes_per_row)
      total_groups = fill_params(direct, image_index, &target);
   if (total_groups == 0 ||
       !record(direct, image, image_index, queue_family_index, total_groups)) {
      direct->api->presented(direct->handle, HAIKU_WL_DIRECT_NOT_PRESENTED);
      direct->not_presented++;
      return false;
   }

   direct->held = true;
   *cmd = (VkCommandBufferSubmitInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
      .commandBuffer = direct->images[image_index].cmd,
   };
   return true;
}


void
wsi_haiku_direct_submitted(struct wsi_haiku_direct *direct, bool submitted)
{
   if (!direct->held)
      return;
   direct->held = false;
   direct->copy_pending = submitted;
   direct->api->presented(direct->handle,
                          submitted ? HAIKU_WL_DIRECT_PRESENTED_ASYNC
                                    : HAIKU_WL_DIRECT_NOT_PRESENTED);
   if (submitted)
      direct->presented++;
   else
      direct->not_presented++;
   if (trace_enabled() && submitted && direct->presented % 600 == 1) {
      fprintf(stderr, "wsi haiku direct: %" PRIu64 " frames into the screen, "
              "%" PRIu64 " not\n", direct->presented, direct->not_presented);
   }
}


void
wsi_haiku_direct_done(struct wsi_haiku_direct *direct, VkFence fence)
{
   if (!direct->copy_pending)
      return;
   direct->copy_pending = false;
   /* Normally signaled already (a CPU image's present waits for it); a
    * lost device fails at once. The server waits for completed() 0.2 s at
    * most before it lets the window system change the window. */
   direct->wsi->WaitForFences(direct->device, 1, &fence, VK_TRUE, 1000000000ull);
   direct->api->completed(direct->handle);
}
