// The hook each driver directory supplies to the shared provider.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct pipe_screen;
/// The index'th supported device, or NULL. Vendor and device stay zero for
/// the software test screen.
struct pipe_screen *tkp_gallium_screen(size_t index, uint32_t *vendor, uint32_t *device);
#ifdef __cplusplus
}
#endif
