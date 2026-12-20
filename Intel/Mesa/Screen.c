#include <string.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include "pipe/p_screen.h"
struct pipe_screen *tkp_iris_screen(size_t index, uint32_t *id);

#ifdef TKP_TEST_SOFTPIPE
#include "softpipe/sp_public.h"
#include "sw/null/null_sw_winsys.h"

// The test library has a different filename and never probes for hardware.
struct pipe_screen *tkp_iris_screen(size_t index, uint32_t *id) {
    if (index) return NULL;
    *id = 0;
    return softpipe_create_screen(null_sw_create());
}
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <i915_drm.h>
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include "iris/drm/iris_drm_public.h"

static const driOptionDescription options[] = {
#include "pipe-loader/driinfo_gallium.h"
#include "iris/driinfo_iris.h"
};

struct pipe_screen *tkp_iris_screen(size_t index, uint32_t *id) {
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
        if (screen) *id = chip;
        return screen;
    }
    return NULL;
}
#endif
