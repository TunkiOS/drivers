// The test library has a different filename and never probes for hardware.
#include <stddef.h>
#include <stdint.h>
#include "pipe/p_screen.h"
#include "Screen.h"
#include "softpipe/sp_public.h"
#include "sw/null/null_sw_winsys.h"

struct pipe_screen *tkp_gallium_screen(size_t index, uint32_t *vendor, uint32_t *device) {
    if (index) return NULL;
    *vendor = *device = 0;
    return softpipe_create_screen(null_sw_create());
}
