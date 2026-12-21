// Run only against the uninstalled Gallium test provider.
#include "TKPMetal.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern TKPStatus TKPMetalOpenDevice(uint32_t, size_t, TKPMetalDevice *);
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; } } while (0)

int main(void) {
    TKPMetalDevice d;
    CHECK(TKPMetalOpenDevice(1, 0, NULL) == kTKPStatusInvalid);
    CHECK(TKPMetalOpenDevice(0, 0, &d) == kTKPStatusUnsupported && !d.handle);
    CHECK(TKPMetalOpenDevice(1, 1, &d) == kTKPStatusUnavailable && !d.handle);
    CHECK(TKPMetalOpenDevice(1, 0, &d) == kTKPStatusSuccess);
    const TKPMetalOperations *o = d.operations;
    TKPMetal_device_properties p = {0};
    o->device_properties_get(d.handle, &p);
    CHECK(p.kind == 3 && p.vendor_id == 0 && p.device_id == 0);
    CHECK(o->device_supports_texture_sample_count(d.handle, 1));
    CHECK(!o->device_supports_texture_sample_count(d.handle, 4));
    char *error = NULL;
#define REJECT(expr) do { CHECK(!(expr) && error && *error); o->string_free(error); error = NULL; } while (0)
    uint8_t bad[96] = {'M','T','L','B'};
    REJECT(o->device_new_library_with_data(d.handle, bad, 4, &error));
    memset(bad + 72, 0xff, 8);
    REJECT(o->device_new_library_with_data(d.handle, bad, sizeof bad, &error));
    REJECT(o->device_new_buffer(d.handle, NULL, UINT64_MAX, 0, &error));
    TKPMetal_texture_descriptor desc = {
        .texture_type = 2, .pixel_format = 80, .width = 2, .height = 2, .depth = 1,
        .array_length = 1, .mipmap_level_count = 1, .sample_count = 1, .usage = 4
    };
    void *t = o->device_new_texture(d.handle, &desc, &error);
    CHECK(t && !error);
    TKPMetalRegion region = {{0,0,0},{2,2,1}};
    uint8_t bytes[16] = {0};
    REJECT(o->texture_get_bytes(t, bytes, 12, 8, 0, region, 0, 0, &error));
    REJECT(o->texture_replace_region(t, region, 0, 0, bytes, 16, UINT64_MAX, 0, &error));
    void *q = o->device_new_command_queue(d.handle, &error);
    CHECK(q && !error);
    void *c = o->command_queue_command_buffer(q, &error);
    CHECK(c && !error);
    TKPMetal_render_pass_descriptor pass = {
        .color_attachments = {{.texture = t, .load_action = 2, .store_action = 1, .clear = {1,0,0,1}}},
        .default_raster_sample_count = 1, .render_target_array_length = 1,
    };
    void *encoder = o->command_buffer_render_command_encoder(c, &pass, &error);
    CHECK(encoder && !error);
    REJECT(o->command_buffer_commit(c, &error));
    CHECK(o->render_encoder_end(encoder, &error));
    CHECK(o->command_buffer_commit(c, &error));
    CHECK(o->command_buffer_wait_until_completed(c, &error));
    CHECK(o->command_buffer_status(c) == 4);
    REJECT(o->command_buffer_commit(c, &error));
    CHECK(o->texture_get_bytes(t, bytes, sizeof bytes, 8, 0, region, 0, 0, &error));
    for (int i = 0; i < 16; i += 4)
        CHECK(bytes[i] == 0 && bytes[i+1] == 0 && bytes[i+2] == 255 && bytes[i+3] == 255);
    o->command_buffer_release(c);

    c = o->command_queue_command_buffer(q, &error);
    CHECK(c && !error);
    encoder = o->command_buffer_render_command_encoder(c, &pass, &error);
    CHECK(encoder && o->render_encoder_draw_primitives(encoder, 3, 0, 3, 1, 0, &error));
    CHECK(o->render_encoder_end(encoder, &error));
    o->texture_release(t); // the pass owns the final texture reference
    o->command_queue_release(q);
    REJECT(o->command_buffer_commit(c, &error)); // missing pipeline
    CHECK(o->command_buffer_status(c) == 5);
    error = o->command_buffer_error(c);
    CHECK(error && strstr(error, "pipeline"));
    o->string_free(error);
    o->command_buffer_release(c);
    o->device_release(d.handle);
    return 0;
}
