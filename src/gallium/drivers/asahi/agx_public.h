/*
 * Copyright 2010 Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct pipe_screen;
struct renderonly;

struct pipe_screen *agx_screen_create(int fd, struct renderonly *ro,
                                      const struct pipe_screen_config *config);

#ifdef __HAIKU__
struct apple_agx_haiku_frame_buffer;
struct pipe_resource;

/* air/OS: the boot frame buffer as a shader storage buffer, where the
 * apple_agx driver hands it out (APPLE_AGX_HAIKU_NR_FRAME_BUFFER) */
struct pipe_resource *
agx_haiku_frame_buffer_create(struct pipe_screen *pscreen,
                              struct apple_agx_haiku_frame_buffer *info);
/* the processor's address of a buffer for as long as it lives */
void *agx_haiku_resource_cpu_map(struct pipe_resource *prsc);
#endif

#ifdef __cplusplus
}
#endif
