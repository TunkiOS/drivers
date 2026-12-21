#include <string.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "drm-uapi/msm_drm.h"
#include "pipe/p_screen.h"
#include "Screen.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"

// The driver's own constructor, which duplicates the descriptor as Iris does.
// fd_drm_screen_create_renderonly would cache the screen under the caller's
// descriptor, which is closed below and whose number open() hands out again.
struct renderonly;
struct pipe_screen *fd_screen_create(int fd, const struct pipe_screen_config *config, struct renderonly *ro);

static const driOptionDescription options[] = {
#include "pipe-loader/driinfo_gallium.h"
#include "freedreno/driinfo_freedreno.h"
};

// The MSM8917's Adreno 308. The msm uapi reports this chip ID for it, and
// GPU ID 308. Freedreno knows the chip ID as its a3xx part FD306A.
#define ADRENO_308_CHIP 0x03000620ull

struct pipe_screen *tkp_gallium_screen(size_t index, uint32_t *vendor, uint32_t *device) {
    // Render nodes only, as on Intel. Match the msm driver by name before its
    // parameter ioctl, then the chip ID, which freedreno also matches on.
    for (int minor = 128; minor < 192; ++minor) {
        char path[64], driver[32] = {0};
        snprintf(path, sizeof path, "/dev/dri/renderD%d", minor);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        struct drm_version version = {.name=driver, .name_len=sizeof driver - 1};
        struct drm_msm_param chip = {.pipe=MSM_PIPE_3D0, .param=MSM_PARAM_CHIP_ID};
        if (ioctl(fd, DRM_IOCTL_VERSION, &version) || strcmp(driver, "msm") ||
            ioctl(fd, DRM_IOCTL_MSM_GET_PARAM, &chip) || chip.value != ADRENO_308_CHIP ||
            index-- != 0) {
            close(fd);
            continue;
        }
        driOptionCache info = {0}, cache = {0};
        driParseOptionInfo(&info, options, ARRAY_SIZE(options));
        struct pipe_screen_config config = {.options=&cache, .options_info=&info};
        struct pipe_screen *screen = fd_screen_create(fd, &config, NULL);
        driDestroyOptionCache(&cache);
        driDestroyOptionInfo(&info);
        close(fd);
        if (screen) {
            *vendor = 0x5143;
            *device = 308;
        }
        return screen;
    }
    return NULL;
}
