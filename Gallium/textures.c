// Draw each fragment function of textures.metal over a 16x16 RGBA8 target and
// check every pixel. The image is 4x4 with a 2x2 second level; the depth
// texture is 0.25 in its left half and 0.75 in its right.
#include "TKPMetal.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint8_t r, g, b, a; } Pixel;

static Pixel level0(int x, int y) { return (Pixel){40 + 60 * x, 40 + 60 * y, 0, 255}; }
static Pixel level1(int x, int y) { return (Pixel){0, 0, 100 + 50 * (x + 2 * y), 255}; }

// The colour each function draws at target pixel (x, y).
static Pixel expect(const char *name, int x, int y) {
    if (!strcmp(name, "sampleBound") || !strcmp(name, "readTexel")) return level0(x / 4, y / 4);
    if (!strcmp(name, "sampleRepeat")) return level0(x / 2 % 4, y / 2 % 4);
    if (!strcmp(name, "sampleLevel") || !strcmp(name, "sampleBias") || !strcmp(name, "sampleGradient"))
        return level1(x / 8, y / 8);
    if (!strcmp(name, "sampleBorder")) {
        // The coordinate (p + 0.5) / 8 - 0.5 is inside the image for p in 4..11.
        if (x < 4 || x > 11 || y < 4 || y > 11) return (Pixel){255, 255, 255, 255};
        return level0((x - 4) / 2, (y - 4) / 2);
    }
    if (!strcmp(name, "compareDepth")) { uint8_t v = x < 8 ? 0 : 255; return (Pixel){v, v, v, 255}; }
    if (!strcmp(name, "sampleDepth")) { uint8_t v = x < 8 ? 64 : 191; return (Pixel){v, v, v, 255}; }
    if (!strcmp(name, "measure")) return (Pixel){64, 32, 128, 255};
    if (!strcmp(name, "tint")) return level0(0, 0);
    // gatherRed: the red of the 2x2 footprint, checked away from the edges.
    // Red depends only on the column, and the order is (i0, i1, i1, i0).
    int i = (x + 2) / 4 - 1, j = i + 1;
    return (Pixel){level0(i, 0).r, level0(j, 0).r, level0(j, 0).r, level0(i, 0).r};
}

static bool near(uint8_t a, uint8_t b) { return a + 1 >= b && b + 1 >= a; }

#define REQUIRE(expr) do { if (!(expr)) { fprintf(stderr, "%s: failed %s\n", name, #expr); goto done; } } while (0)

static int draw(TKPMetalDevice device, void *library, void *vertex, const char *name, void **resources) {
    const TKPMetalOperations *o = device.operations;
    char *error = NULL;
    void *fragment = NULL, *pipeline = NULL, *target = NULL, *queue = NULL, *cmd = NULL, *encoder = NULL;
    int result = 1;
    REQUIRE((fragment = o->library_new_function_with_name(library, name, &error)));
    TKPMetal_render_pipeline_descriptor d = {
        .vertex_function = vertex, .fragment_function = fragment,
        .color_attachments = {{.pixel_format = 70, .write_mask = 15,
            .source_rgb_blend_factor = 1, .source_alpha_blend_factor = 1}},
        .raster_sample_count = 1, .rasterization_enabled = true,
    };
    REQUIRE((pipeline = o->device_new_render_pipeline_state(device.handle, &d, &error)));
    TKPMetal_texture_descriptor desc = {
        .texture_type = 2, .pixel_format = 70, .width = 16, .height = 16, .depth = 1,
        .mipmap_level_count = 1, .sample_count = 1, .array_length = 1, .usage = 4,
    };
    REQUIRE((target = o->device_new_texture(device.handle, &desc, &error)));
    TKPMetal_render_pass_descriptor pass = {
        .color_attachments = {{.texture = target, .load_action = 2, .store_action = 1}},
        .render_target_array_length = 1, .default_raster_sample_count = 1,
    };
    REQUIRE((queue = o->device_new_command_queue(device.handle, &error)));
    REQUIRE((cmd = o->command_queue_command_buffer(queue, &error)));
    REQUIRE((encoder = o->command_buffer_render_command_encoder(cmd, &pass, &error)));
    REQUIRE(o->render_encoder_set_render_pipeline_state(encoder, pipeline, &error));
    REQUIRE(o->render_encoder_set_vertex_buffer(encoder, resources[0], 0, 0, &error));
    REQUIRE(o->render_encoder_set_vertex_buffer(encoder, resources[1], 0, 1, &error));
    REQUIRE(o->render_encoder_set_vertex_texture(encoder, resources[2], 0, &error));
    REQUIRE(o->render_encoder_set_vertex_sampler_state(encoder, resources[4], 0, &error));
    REQUIRE(o->render_encoder_set_fragment_texture(encoder, resources[2], 0, &error));
    REQUIRE(o->render_encoder_set_fragment_texture(encoder, resources[3], 1, &error));
    REQUIRE(o->render_encoder_set_fragment_sampler_state(encoder, resources[4], 0, &error));
    REQUIRE(o->render_encoder_draw_primitives(encoder, 3, 0, 6, 1, 0, &error));
    bool ended = o->render_encoder_end(encoder, &error);
    encoder = NULL;
    REQUIRE(ended);
    REQUIRE(o->command_buffer_commit(cmd, &error));
    REQUIRE(o->command_buffer_wait_until_completed(cmd, &error));
#ifdef CHECK_COMPILE_ONLY
    // The no-op DRM shim never executes a batch.
    printf("%s: compiled and submitted\n", name);
#else
    Pixel pixels[16 * 16];
    TKPMetalRegion region = {{0, 0, 0}, {16, 16, 1}};
    REQUIRE(o->texture_get_bytes(target, pixels, sizeof pixels, 64, 0, region, 0, 0, &error));
    bool gather = !strcmp(name, "gatherRed");
    int wrong = 0, checked = 0;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
            if (gather && (x < 2 || x > 13 || y < 2 || y > 13)) continue;
            Pixel got = pixels[y * 16 + x], want = expect(name, x, y);
            checked++;
            if (near(got.r, want.r) && near(got.g, want.g) && near(got.b, want.b) && near(got.a, want.a)) continue;
            if (!wrong++)
                fprintf(stderr, "%s: pixel %d,%d is %u %u %u %u, expected %u %u %u %u\n", name, x, y,
                        got.r, got.g, got.b, got.a, want.r, want.g, want.b, want.a);
        }
    REQUIRE(!wrong);
    printf("%s: %d pixels match\n", name, checked);
#endif
    result = 0;
done:
    if (error) { fprintf(stderr, "%s: %s\n", name, error); o->string_free(error); }
    if (encoder) o->render_encoder_release(encoder);
    if (cmd) o->command_buffer_release(cmd);
    if (queue) o->command_queue_release(queue);
    if (target) o->texture_release(target);
    if (pipeline) o->render_pipeline_release(pipeline);
    if (fragment) o->function_release(fragment);
    return result;
}

int main(int argc, char **argv) {
    const char *name = "setup";
    if (argc != 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f || fseek(f, 0, SEEK_END)) return 2;
    long length = ftell(f);
    if (length <= 0) return 2;
    rewind(f);
    void *data = malloc(length);
    if (!data || fread(data, 1, length, f) != (size_t)length) return 2;
    fclose(f);
    extern TKPStatus TKPMetalOpenDevice(uint32_t, size_t, TKPMetalDevice *);
    TKPMetalDevice device;
    if (TKPMetalOpenDevice(kTKPMetalVersion, 0, &device)) {
        fprintf(stderr, "No compatible device\n");
        return 1;
    }
    const TKPMetalOperations *o = device.operations;
    printf("device: %s\n", o->device_name(device.handle));
    char *error = NULL;
    void *library = NULL, *vertex = NULL, *resources[5] = {0};
    int result = 1;
    const float positions[6][4] = {{-1,-1,0,1}, {-1,1,0,1}, {1,1,0,1}, {-1,-1,0,1}, {1,1,0,1}, {1,-1,0,1}};
    const float coordinates[6][2] = {{0,1}, {0,0}, {1,0}, {0,1}, {1,0}, {1,1}};
    Pixel image[16], small[4];
    float depths[16];
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            image[y * 4 + x] = level0(x, y);
            depths[y * 4 + x] = x < 2 ? 0.25f : 0.75f;
        }
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++) small[y * 2 + x] = level1(x, y);
    REQUIRE((library = o->device_new_library_with_data(device.handle, data, length, &error)));
    REQUIRE((vertex = o->library_new_function_with_name(library, "drawQuad", &error)));
    REQUIRE((resources[0] = o->device_new_buffer(device.handle, positions, sizeof positions, 0, &error)));
    REQUIRE((resources[1] = o->device_new_buffer(device.handle, coordinates, sizeof coordinates, 0, &error)));
    TKPMetal_texture_descriptor desc = {
        .texture_type = 2, .pixel_format = 70, .width = 4, .height = 4, .depth = 1,
        .mipmap_level_count = 2, .sample_count = 1, .array_length = 1, .usage = 1,
    };
    REQUIRE((resources[2] = o->device_new_texture(device.handle, &desc, &error)));
    TKPMetalRegion whole = {{0, 0, 0}, {4, 4, 1}}, half = {{0, 0, 0}, {2, 2, 1}};
    REQUIRE(o->texture_replace_region(resources[2], whole, 0, 0, image, sizeof image, 16, 0, &error));
    REQUIRE(o->texture_replace_region(resources[2], half, 1, 0, small, sizeof small, 8, 0, &error));
    desc.pixel_format = 252;
    desc.mipmap_level_count = 1;
    REQUIRE((resources[3] = o->device_new_texture(device.handle, &desc, &error)));
    REQUIRE(o->texture_replace_region(resources[3], whole, 0, 0, depths, sizeof depths, 16, 0, &error));
    TKPMetal_sampler_descriptor nearest = {.normalized_coordinates = true, .lod_max_clamp = 1000};
    REQUIRE((resources[4] = o->device_new_sampler_state(device.handle, &nearest, &error)));
    const char *functions[] = {"sampleBound", "sampleRepeat", "sampleLevel", "sampleBias", "sampleGradient",
                               "sampleBorder", "readTexel", "compareDepth", "sampleDepth", "measure", "tint",
                               "gatherRed"};
    int failed = 0;
    for (size_t i = 0; i < sizeof functions / sizeof *functions; i++) {
#ifdef CHECK_COMPILE_ONLY
        // Gathering needs a GPU that can; the a3xx cannot.
        if (!strcmp(functions[i], "gatherRed")) continue;
#endif
        failed |= draw(device, library, vertex, functions[i], resources);
    }
    result = failed;
done:
    if (error) { fprintf(stderr, "%s\n", error); o->string_free(error); }
    if (resources[4]) o->sampler_state_release(resources[4]);
    for (int i = 2; i < 4; i++) if (resources[i]) o->texture_release(resources[i]);
    for (int i = 0; i < 2; i++) if (resources[i]) o->buffer_release(resources[i]);
    if (vertex) o->function_release(vertex);
    if (library) o->library_release(library);
    o->device_release(device.handle);
    free(data);
    return result;
}
