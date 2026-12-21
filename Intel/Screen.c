#include <string.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <i915_drm.h>
#include "pipe/p_screen.h"
#include "Screen.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include "iris/drm/iris_drm_public.h"

static const driOptionDescription options[] = {
#include "pipe-loader/driinfo_gallium.h"
#include "iris/driinfo_iris.h"
};

struct pipe_screen *tkp_gallium_screen(size_t index, uint32_t *vendor, uint32_t *device) {
    // Render nodes only. Never open a display master or ask a loader to
    // substitute another driver. Match physical i915 before vendor ioctls.
    for (int minor = 128; minor < 192; ++minor) {
        char path[64], driver[32] = {0};
        snprintf(path, sizeof path, "/dev/dri/renderD%d", minor);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        struct drm_version version = {.name=driver, .name_len=sizeof driver - 1};
        int chip = 0;
        struct drm_i915_getparam param = {.param=I915_PARAM_CHIPSET_ID, .value=&chip};
        if (ioctl(fd, DRM_IOCTL_VERSION, &version) || strcmp(driver, "i915") ||
            ioctl(fd, DRM_IOCTL_I915_GETPARAM, &param) || (chip != 0x162b && chip != 0x46a6) ||
            index-- != 0) {
            close(fd);
            continue;
        }
        driOptionCache info = {0}, cache = {0};
        driParseOptionInfo(&info, options, ARRAY_SIZE(options));
        struct pipe_screen_config config = {.options=&cache, .options_info=&info};
        struct pipe_screen *screen = iris_drm_screen_create(fd, &config);
        driDestroyOptionCache(&cache);
        driDestroyOptionInfo(&info);
        close(fd);
        if (screen) {
            *vendor = 0x8086;
            *device = chip;
        }
        return screen;
    }
    return NULL;
}
