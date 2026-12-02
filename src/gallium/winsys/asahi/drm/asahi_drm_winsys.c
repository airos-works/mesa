/*
 * Copyright 2014 Broadcom
 * Copyright 2018 Alyssa Rosenzweig
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "util/format/u_format.h"
#include "util/os_file.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_screen.h"

#include "asahi/agx_public.h"
#include "drm-uapi/drm.h"
#include "renderonly/renderonly.h"
#include "asahi_drm_public.h"

#ifdef __HAIKU__
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include "pipe/p_screen.h"

/* Haiku's EGL has no pipe loader to make the driver's options: its own
 * defaults (driinfo_asahi.h) when the caller gives none. */
static const driOptionDescription asahi_driconf[] = {
#include "asahi/driinfo_asahi.h"
};
#endif

static struct pipe_screen *
asahi_screen_create(int fd, const struct pipe_screen_config *config,
                    struct renderonly *ro)
{
   return agx_screen_create(fd, ro, config);
}

struct pipe_screen *
asahi_drm_screen_create(int fd, const struct pipe_screen_config *config)
{
#ifdef __HAIKU__
   static driOptionCache option_info, options;
   static struct pipe_screen_config defaults;
   if (config == NULL) {
      if (defaults.options_info == NULL) {
         driParseOptionInfo(&option_info, asahi_driconf,
                            ARRAY_SIZE(asahi_driconf));
         defaults.options = &options;
         defaults.options_info = &option_info;
      }
      config = &defaults;
   }
#endif
   return u_pipe_screen_lookup_or_create(os_dupfd_cloexec(fd), config, NULL,
                                         asahi_screen_create);
}

struct pipe_screen *
asahi_drm_screen_create_renderonly(int fd, struct renderonly *ro,
                                   const struct pipe_screen_config *config)
{
   return u_pipe_screen_lookup_or_create(os_dupfd_cloexec(fd), config, ro,
                                         asahi_screen_create);
}
