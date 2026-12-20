// Load the stock app's shader library through a real PAL device.
#include "TKPMetal.h"
#include <stdio.h>
#include <stdlib.h>

#include <string.h>

// Draw through the real reflection shaders with identity projection and a
// constant red input. Read back the blue tint in the middle of a BGRA8 sRGB target.
static int draw(TKPMetalDevice device, void *pipeline, char **error) {
    const TKPMetalOperations *o = device.operations;
    void *queue = NULL, *cmd = NULL, *encoder = NULL, *vertices = NULL;
    void *source = NULL, *target = NULL, *depth = NULL;
    int result = 1;
    const float quad[6][6] = {
        {-1,-1,0,1,0,1}, {-1,1,0,1,0,0}, {1,1,0,1,1,0},
        {-1,-1,0,1,0,1}, {1,1,0,1,1,0}, {1,-1,0,1,1,1},
    };
    const float matrix[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    TKPMetal_texture_descriptor desc = {
        .texture_type = 2, .pixel_format = 81, .width = 16, .height = 16, .depth = 1,
        .sample_count = 1, .mipmap_level_count = 1, .array_length = 1, .usage = 1,
    };
    TKPMetalRegion region = {{0,0,0}, {16,16,1}};
    unsigned char pixels[16 * 16 * 4] = {0};
    for (size_t i = 0; i < sizeof pixels; i += 4) pixels[i+2] = pixels[i+3] = 255;
#define REQUIRE(expr) do { if (!(expr)) { fprintf(stderr, "Failed: %s\n", #expr); goto done; } } while (0)
    REQUIRE(o->device_new_texture && o->texture_release && o->texture_get_bytes && o->texture_replace_region);
    REQUIRE(o->device_new_buffer && o->buffer_release && o->device_new_command_queue && o->command_queue_release);
    REQUIRE(o->command_queue_command_buffer && o->command_buffer_release && o->command_buffer_commit &&
        o->command_buffer_wait_until_completed && o->command_buffer_render_command_encoder);
    REQUIRE(o->render_encoder_set_vertex_bytes && o->render_encoder_set_vertex_buffer &&
        o->render_encoder_set_fragment_texture && o->render_encoder_set_render_pipeline_state &&
        o->render_encoder_draw_primitives && o->render_encoder_end && o->render_encoder_release);
    REQUIRE((vertices = o->device_new_buffer(device.handle, quad, sizeof quad, 0, error)));
    REQUIRE((source = o->device_new_texture(device.handle, &desc, error)));
    REQUIRE(o->texture_replace_region(source, region, 0, 0, pixels, sizeof pixels, 64, 0, error));
    desc.usage = 4;
    REQUIRE((target = o->device_new_texture(device.handle, &desc, error)));
    desc.pixel_format = 252;
    desc.resource_options = 32;
    REQUIRE((depth = o->device_new_texture(device.handle, &desc, error)));
    TKPMetal_render_pass_descriptor pass = {
        .color_attachments = {{.texture = target, .load_action = 2, .store_action = 1}},
        .depth_attachment = {.texture = depth, .load_action = 2, .clear = {1}},
        .render_target_array_length = 1, .default_raster_sample_count = 1,
    };
    REQUIRE((queue = o->device_new_command_queue(device.handle, error)));
    REQUIRE((cmd = o->command_queue_command_buffer(queue, error)));
    REQUIRE((encoder = o->command_buffer_render_command_encoder(cmd, &pass, error)));
    REQUIRE(o->render_encoder_set_render_pipeline_state(encoder, pipeline, error));
    REQUIRE(o->render_encoder_set_vertex_bytes(encoder, matrix, sizeof matrix, 2, error));
    REQUIRE(o->render_encoder_set_vertex_buffer(encoder, vertices, 0, 0, error));
    REQUIRE(o->render_encoder_set_fragment_texture(encoder, source, 0, error));
    REQUIRE(o->render_encoder_draw_primitives(encoder, 3, 0, 6, 1, 0, error));
    bool ended = o->render_encoder_end(encoder, error);
    encoder = NULL;
    REQUIRE(ended);
    REQUIRE(o->command_buffer_commit(cmd, error));
    REQUIRE(o->command_buffer_wait_until_completed(cmd, error));
    memset(pixels, 0, sizeof pixels);
    REQUIRE(o->texture_get_bytes(target, pixels, sizeof pixels, 64, 0, region, 0, 0, error));
    unsigned char *p = pixels + (16 * 8 + 8) * 4;
    printf("center BGRA %u %u %u %u\n", p[0], p[1], p[2], p[3]);
    REQUIRE(p[0] >= 36 && p[0] <= 42 && p[1] == 0 && p[2] >= 250 && p[3] >= 248 && p[3] <= 252);
    result = 0;
done:
    if (encoder) o->render_encoder_release(encoder);
    if (cmd) o->command_buffer_release(cmd);
    if (queue) o->command_queue_release(queue);
    if (vertices) o->buffer_release(vertices);
    if (depth) o->texture_release(depth);
    if (source) o->texture_release(source);
    if (target) o->texture_release(target);
    return result;
#undef REQUIRE
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f || fseek(f, 0, SEEK_END)) return 2;
    long length = ftell(f);
    if (length <= 0) return 2;
    rewind(f);
    void *data = malloc(length);
    if (!data || fread(data, 1, length, f) != (size_t)length) return 2;
    fclose(f);
    const TKPInterface *platform = TKPGetInterface(kTKPVersion);
    const TKPMetalInterface *api = platform->extension(kTKPMetalExtension, kTKPMetalVersion);
    TKPMetalDevice device;
    if (!api || api->openDevice(0, &device)) { fprintf(stderr, "No Metal device\n"); return 1; }
    const TKPMetalOperations *o = device.operations;
    printf("device: %s\n", o->device_name(device.handle));
    char *error = NULL;
    void *library = NULL;
    void *functions[4] = {0};
    int result = 1;
    const char *names[] = {"templeTransformAndLightingShader", "templeSamplingFragmentShader",
                           "reflectionQuadTransformShader", "reflectionQuadFragmentShader"};
    if (!o->device_new_library_with_data || !o->library_new_function_with_name ||
        !o->function_release || !o->library_release) goto done;
    library = o->device_new_library_with_data(device.handle, data, length, &error);
    if (!library) goto done;
    for (int i = 0; i < 4; i++) {
        functions[i] = o->library_new_function_with_name(library, names[i], &error);
        if (!functions[i]) goto done;
        puts(names[i]);
    }
    if (!o->device_new_render_pipeline_state || !o->render_pipeline_release) goto done;
    for (int i = 0; i < 2; ++i) {
        TKPMetal_render_pipeline_descriptor d = {
            .vertex_function = functions[2*i], .fragment_function = functions[2*i+1],
            .color_attachments = {{ .pixel_format = 81, .write_mask = 15,
                .source_rgb_blend_factor = 1, .source_alpha_blend_factor = 1 }},
            .depth_attachment_pixel_format = 252, // Depth32Float
            .raster_sample_count = 1, .rasterization_enabled = true,
        };
        if (!i) {
            d.has_vertex_descriptor = true;
            d.attributes[0] = (TKPMetal_vertex_attribute){30, 0, 0}; // float3
            d.attributes[1] = (TKPMetal_vertex_attribute){29, 0, 1}; // float2
            d.attributes[2] = (TKPMetal_vertex_attribute){30, 8, 1};
            d.layouts[0] = (TKPMetal_vertex_layout){16, 1, 1};
            d.layouts[1] = (TKPMetal_vertex_layout){20, 1, 1};
        }
        void *pipeline = o->device_new_render_pipeline_state(device.handle, &d, &error);
        if (!pipeline) goto done;
        int failed = i && draw(device, pipeline, &error);
        o->render_pipeline_release(pipeline);
        if (failed) goto done;
        puts(i ? "quad pipeline created" : "temple pipeline created");
    }
    result = 0;
done:
    if (error) { fprintf(stderr, "%s\n", error); o->string_free(error); }
    for (int i = 0; i < 4; i++) if (functions[i]) o->function_release(functions[i]);
    if (library) o->library_release(library);
    o->device_release(device.handle);
    free(data);
    return result;
}
