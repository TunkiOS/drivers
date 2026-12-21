// One serial Gallium context per device. Commands retain typed resources and
// defer every draw until commit. A commit completes only after the pipe fence.
#include "Air.hpp"
#include "Screen.h"
#include "TKPMetal.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_set>
#include <vector>
#include "compiler/glsl_types.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/u_draw.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"

namespace Gallium {
using H = TKPMetal_handle;
using Err = TKPMetal_error;
template<class T> using Ref = std::shared_ptr<T>;
template<class T> Ref<T> get(H h) {
    if (!h) throw std::runtime_error("Missing Metal object");
    return *static_cast<Ref<T> *>(h);
}
template<class T> H own(Ref<T> value) { return new Ref<T>(std::move(value)); }
template<class T> void drop(H h) { delete static_cast<Ref<T> *>(h); }
template<class F> auto checked(Err e, F fn) noexcept -> decltype(fn()) {
    try { return fn(); }
    catch (const std::exception &error) { if (e) *e = strdup(error.what()); }
    catch (...) { if (e) *e = strdup("Gallium provider failure"); }
    return {};
}
void check(bool pass, const char *why) {
    if (!pass) throw std::runtime_error(why);
}
// Drivers build internal shaders with GLSL types. Iris takes the table itself,
// freedreno expects the API frontend to, and this provider is that frontend.
struct TypeTable {
    TypeTable() { glsl_type_singleton_init_or_ref(); }
    ~TypeTable() { glsl_type_singleton_decref(); }
    TypeTable(const TypeTable &) = delete;
    TypeTable &operator=(const TypeTable &) = delete;
};
struct Device {
    // Declared first: held before the screen exists and after it is gone.
    TypeTable types;
    uint32_t vendor = 0, id = 0;
    pipe_screen *screen;
    pipe_context *ctx;
    std::recursive_mutex mutex;
    explicit Device(size_t index) : screen(tkp_gallium_screen(index, &vendor, &id)) {
        check(screen, "No compatible render node");
        if (!screen->nir_options[MESA_SHADER_VERTEX] || !screen->nir_options[MESA_SHADER_FRAGMENT]) {
            screen->destroy(screen);
            throw std::runtime_error("Driver has no NIR support");
        }
        ctx = screen->context_create(screen, nullptr, 0);
        if (!ctx) {
            screen->destroy(screen);
            throw std::runtime_error("Cannot create Gallium context");
        }
    }
    ~Device() { ctx->destroy(ctx); screen->destroy(screen); }
    void wait() {
        pipe_fence_handle *fence = nullptr;
        ctx->flush(ctx, &fence, 0);
        check(fence, "Missing submission fence");
        bool ready = screen->fence_finish(screen, ctx, fence, UINT64_MAX);
        screen->fence_reference(screen, &fence, nullptr);
        check(ready, "GPU wait failed");
    }
};
struct Resource {
    Ref<Device> device;
    pipe_resource *res = nullptr;
    explicit Resource(Ref<Device> dev) : device(dev) {}
    ~Resource() { pipe_resource_reference(&res, nullptr); }
};
struct Buffer : Resource {
    std::vector<uint8_t> bytes;
    Buffer(Ref<Device> dev, const void *data, uint64_t length) : Resource(dev) {
        check(length && length <= (256u << 20), "Buffer length out of range");
        bytes.resize(length);
        if (data) memcpy(bytes.data(), data, length);
        res = pipe_buffer_create(dev->screen, PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_INDEX_BUFFER |
                                PIPE_BIND_SHADER_BUFFER | PIPE_BIND_CONSTANT_BUFFER, PIPE_USAGE_STREAM, length);
        check(res, "Buffer allocation failed");
    }
    void upload() {
        pipe_buffer_write(device->ctx, res, 0, bytes.size(), bytes.data());
    }
};
pipe_format pixel(uint32_t format) {
    switch (format) {
    case 70: return PIPE_FORMAT_R8G8B8A8_UNORM;
    case 71: return PIPE_FORMAT_R8G8B8A8_SRGB;
    case 80: return PIPE_FORMAT_B8G8R8A8_UNORM;
    case 81: return PIPE_FORMAT_B8G8R8A8_SRGB;
    case 252: return PIPE_FORMAT_Z32_FLOAT;
    default: throw std::runtime_error("Unsupported pixel format");
    }
}
struct Texture : Resource {
    TKPMetal_texture_descriptor desc;
    Texture(Ref<Device> dev, TKPMetal_texture_descriptor info) : Resource(dev), desc(info) {
        check(info.texture_type == 2 && info.sample_count == 1 && info.array_length == 1 &&
              info.width && info.width <= 8192 && info.height && info.height <= 8192 && info.depth == 1 &&
              info.mipmap_level_count && info.mipmap_level_count <= 14 &&
              std::max(info.width, info.height) >> (info.mipmap_level_count - 1),
              "Expected a single-sample 2D texture");
        pipe_resource tmpl{};
        tmpl.target = PIPE_TEXTURE_2D;
        tmpl.format = pixel(info.pixel_format);
        tmpl.width0 = info.width;
        tmpl.height0 = info.height;
        tmpl.depth0 = tmpl.array_size = 1;
        tmpl.last_level = info.mipmap_level_count - 1;
        // MTLTextureUsageShaderRead lets a shader sample the depth texture.
        tmpl.bind = info.pixel_format == 252 ?
            PIPE_BIND_DEPTH_STENCIL | (info.usage & 1 ? PIPE_BIND_SAMPLER_VIEW : 0) :
            (PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
        res = dev->screen->resource_create(dev->screen, &tmpl);
        check(res, "Texture allocation failed");
    }
    void transfer(TKPMetalRegion r, uint64_t level, uint64_t slice, void *data,
                  size_t len, uint64_t pitch, bool write) {
        check(data && !slice && level <= res->last_level && !r.origin.z && r.size.depth == 1,
              "Invalid texture subresource");
        unsigned w = std::max(1u, res->width0 >> level), h = std::max(1u, res->height0 >> level);
        check(r.size.width && r.size.height && r.origin.x < w && r.origin.y < h &&
              r.size.width <= w - r.origin.x && r.size.height <= h - r.origin.y &&
              pitch >= r.size.width * 4 && pitch <= len / r.size.height, "Invalid texture region");
        std::lock_guard guard(device->mutex);
        pipe_transfer *map = nullptr;
        auto *p = static_cast<uint8_t *>(pipe_texture_map(device->ctx, res, level, 0,
            write ? PIPE_MAP_WRITE : PIPE_MAP_READ, r.origin.x, r.origin.y, r.size.width, r.size.height, &map));
        check(p, "Texture map failed");
        for (size_t y = 0; y < r.size.height; y++) {
            auto *client = static_cast<uint8_t *>(data) + pitch * y;
            auto *mapped = p + map->stride * y;
            memcpy(write ? mapped : client, write ? client : mapped, r.size.width * 4);
        }
        device->ctx->texture_unmap(device->ctx, map);
    }
};

// Metal sampler descriptor values: address modes clamp to edge, mirror clamp
// to edge, repeat, mirror repeat, clamp to zero and clamp to border colour;
// nearest and linear filters; no, nearest and linear mip filtering; border
// colours transparent black, opaque black and opaque white; and comparisons
// in Gallium's order.
struct SamplerState { TKPMetal_sampler_descriptor desc; };
void validate(const TKPMetal_sampler_descriptor &s) {
    check(s.min_filter < 2 && s.mag_filter < 2 && s.mip_filter < 3 && s.s_address_mode < 6 &&
          s.t_address_mode < 6 && s.r_address_mode < 6 && s.border_color < 3 && s.compare_function < 8 &&
          s.max_anisotropy <= 16 && s.lod_min_clamp >= 0 && s.lod_min_clamp <= s.lod_max_clamp,
          "Invalid sampler descriptor");
}
pipe_sampler_state samplerState(pipe_screen *screen, const TKPMetal_sampler_descriptor &s, bool compare,
                                pipe_format format) {
    validate(s);
    bool zero = false, border = false;
    auto wrap = [&](uint32_t mode) -> unsigned {
        switch (mode) {
        case 0: return PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        case 1:
            check(screen->caps.texture_mirror_clamp_to_edge, "The GPU cannot mirror clamp to edge");
            return PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE;
        case 2: return PIPE_TEX_WRAP_REPEAT;
        case 3: return PIPE_TEX_WRAP_MIRROR_REPEAT;
        case 4: zero = true; return PIPE_TEX_WRAP_CLAMP_TO_BORDER;
        default: border = true; return PIPE_TEX_WRAP_CLAMP_TO_BORDER;
        }
    };
    pipe_sampler_state state{};
    state.wrap_s = wrap(s.s_address_mode);
    state.wrap_t = wrap(s.t_address_mode);
    state.wrap_r = wrap(s.r_address_mode);
    // Clamp to zero borders in transparent black, so it shares the one border
    // colour only with a sampler whose colour is transparent black.
    check(!(zero && border) || !s.border_color, "Clamp to zero needs a transparent black border");
    float alpha = border && s.border_color ? 1.f : 0.f, rgb = border && s.border_color == 2 ? 1.f : 0.f;
    state.border_color = {{rgb, rgb, rgb, alpha}};
    state.border_color_format = format;
    state.min_img_filter = s.min_filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    state.mag_img_filter = s.mag_filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    state.min_mip_filter = s.mip_filter == 2 ? PIPE_TEX_MIPFILTER_LINEAR :
                           s.mip_filter ? PIPE_TEX_MIPFILTER_NEAREST : PIPE_TEX_MIPFILTER_NONE;
    state.unnormalized_coords = !s.normalized_coordinates;
    if (s.max_anisotropy > 1)
        state.max_anisotropy = unsigned(std::min<float>(s.max_anisotropy, screen->caps.max_texture_anisotropy));
    // Metal's default maximum is effectively unbounded. No texture has more
    // than 14 levels, and drivers store the clamp in a few fixed-point bits.
    state.max_lod = std::min(s.lod_max_clamp, 16.f);
    state.min_lod = std::min(s.lod_min_clamp, state.max_lod);
    if (compare) {
        state.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
        state.compare_func = s.compare_function;
    }
    return state;
}

struct Pipeline {
    Ref<Device> device;
    Link link;
    void *vs = nullptr, *fs = nullptr, *elements = nullptr;
    unsigned vertexMask = 0;
    uint32_t color, depth;
    Pipeline(Ref<Device> dev, const TKPMetal_render_pipeline_descriptor &p) :
        device(dev), color(p.color_attachments[0].pixel_format), depth(p.depth_attachment_pixel_format) {
        auto vertex = get<Function>(p.vertex_function);
        auto fragment = get<Function>(p.fragment_function);
        check(vertex->vertex && !fragment->vertex && p.raster_sample_count == 1 && p.rasterization_enabled &&
              !p.stencil_attachment_pixel_format && !p.color_attachments[0].blending_enabled &&
              p.color_attachments[0].write_mask == 15, "Unsupported render pipeline");
        for (int i = 1; i < 8; i++) check(!p.color_attachments[i].pixel_format, "Multiple color targets");
        pipe_vertex_element attrs[16]{};
        unsigned count = 0;
        if (p.has_vertex_descriptor) {
            for (unsigned i = 0; i < 31; ++i) {
                auto a = p.attributes[i];
                if (!a.format) continue;
                check(i == count && i < 16 && a.buffer_index < 16 && a.offset <= UINT16_MAX &&
                      p.layouts[a.buffer_index].step_function == 1, "Unsupported vertex layout");
                auto &v = attrs[count++];
                v.vertex_buffer_index = a.buffer_index;
                v.src_stride = p.layouts[a.buffer_index].stride;
                v.src_offset = a.offset;
                switch (a.format) {
                case 28: v.src_format = PIPE_FORMAT_R32_FLOAT; break;
                case 29: v.src_format = PIPE_FORMAT_R32G32_FLOAT; break;
                case 30: v.src_format = PIPE_FORMAT_R32G32B32_FLOAT; break;
                case 31: v.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT; break;
                default: throw std::runtime_error("Unsupported vertex format");
                }
                vertexMask |= 1u << a.buffer_index;
            }
        }
        auto *ctx = dev->ctx;
        std::lock_guard guard(dev->mutex);
        try {
            pipe_shader_state shader{};
            shader.type = PIPE_SHADER_IR_NIR;
            shader.ir.nir = translate(dev->screen, *vertex, link);
            vs = ctx->create_vs_state(ctx, &shader);
            check(vs, "Vertex compilation failed");
            shader.ir.nir = translate(dev->screen, *fragment, link);
            fs = ctx->create_fs_state(ctx, &shader);
            check(fs, "Fragment compilation failed");
            elements = ctx->create_vertex_elements_state(ctx, count, attrs);
            check(elements, "Vertex layout creation failed");
        } catch (...) { release(); throw; }
    }
    void release() {
        auto *ctx = device->ctx;
        if (vs) ctx->delete_vs_state(ctx, vs);
        if (fs) ctx->delete_fs_state(ctx, fs);
        if (elements) ctx->delete_vertex_elements_state(ctx, elements);
    }
    ~Pipeline() { std::lock_guard guard(device->mutex); release(); }
};
struct Depth { unsigned compare; bool write; };
struct Binding { Ref<Buffer> buffer; uint64_t offset = 0; };
struct Draw {
    Ref<Pipeline> pipeline;
    Ref<Depth> depth;
    unsigned cull = 0;
    std::array<Binding,16> vertex{}, fragment{};
    // Indexed by stage: vertex, then fragment.
    std::array<std::array<Ref<Texture>,16>,2> textures{};
    std::array<std::array<Ref<SamplerState>,16>,2> samplers{};
    Ref<Buffer> indices;
    unsigned indexSize = 0, start = 0, count = 0;
};
struct Pass {
    Ref<Texture> color, depth;
    TKPMetal_render_pass_descriptor desc;
    std::vector<Draw> draws;
    Pass(const TKPMetal_render_pass_descriptor &p) : color(get<Texture>(p.color_attachments[0].texture)), desc(p) {
        if (p.depth_attachment.texture) depth = get<Texture>(p.depth_attachment.texture);
        check(!p.color_attachments[0].level && !p.color_attachments[0].resolve_texture &&
              !p.stencil_attachment.texture && !p.depth_attachment.level && !p.visibility_result_buffer,
              "Unsupported attachment");
        for (int i = 1; i < 8; ++i) check(!p.color_attachments[i].texture, "Multiple targets unavailable");
        if (depth) check(depth->desc.width == color->desc.width && depth->desc.height == color->desc.height &&
                        depth->desc.pixel_format == 252, "Depth target mismatch");
    }
    void run(Device &dev);
};
struct Command {
    Ref<Device> device;
    std::vector<std::function<void(Device &)>> steps;
    std::atomic<uint32_t> status{0};
    bool encoding = false;
    std::string error;
    explicit Command(Ref<Device> d) : device(d) {}
};
struct Encoder {
    Ref<Command> command;
    Ref<Pass> pass;
    Draw state;
    explicit Encoder(Ref<Command> c) : command(c) {
        check(!c->status && !c->encoding, "Command buffer unavailable");
        c->encoding = true;
    }
    ~Encoder() { command->encoding = false; }
};

constexpr mesa_shader_stage stages[] = {MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT};
struct Bound {
    pipe_context *ctx;
    void *blend = nullptr, *raster = nullptr, *depth = nullptr;
    std::array<std::vector<void *>,2> samplers;
    std::array<unsigned,2> views{};
    ~Bound() {
        for (unsigned i = 0; i < 2; ++i) {
            if (views[i]) ctx->set_sampler_views(ctx, stages[i], 0, 0, views[i], nullptr);
            if (samplers[i].empty()) continue;
            std::vector<void *> empty(samplers[i].size());
            ctx->bind_sampler_states(ctx, stages[i], 0, empty.size(), empty.data());
            for (auto *state : samplers[i]) if (state) ctx->delete_sampler_state(ctx, state);
        }
        ctx->bind_vs_state(ctx, nullptr);
        ctx->bind_fs_state(ctx, nullptr);
        ctx->bind_vertex_elements_state(ctx, nullptr);
        ctx->set_vertex_buffers(ctx, 0, nullptr);
        ctx->bind_blend_state(ctx, nullptr);
        ctx->bind_rasterizer_state(ctx, nullptr);
        ctx->bind_depth_stencil_alpha_state(ctx, nullptr);
        if (blend) ctx->delete_blend_state(ctx, blend);
        if (raster) ctx->delete_rasterizer_state(ctx, raster);
        if (depth) ctx->delete_depth_stencil_alpha_state(ctx, depth);
    }
};
void Pass::run(Device &dev) {
    auto *ctx = dev.ctx;
    check(color->device.get() == &dev && (!depth || depth->device.get() == &dev),
          "Attachment belongs to another device");
    pipe_framebuffer_state fb{};
    fb.width = color->desc.width;
    fb.height = color->desc.height;
    fb.layers = fb.samples = 1;
    fb.nr_cbufs = 1;
    fb.cbufs[0].texture = color->res;
    fb.cbufs[0].format = color->res->format;
    if (depth) {
        fb.zsbuf.texture = depth->res;
        fb.zsbuf.format = depth->res->format;
    }
    ctx->set_framebuffer_state(ctx, &fb);
    pipe_viewport_state viewport{};
    viewport.scale[0] = viewport.translate[0] = fb.width * 0.5f;
    viewport.translate[1] = fb.height * 0.5f;
    viewport.scale[1] = -viewport.translate[1];
    viewport.scale[2] = 1.f;
    ctx->set_viewport_states(ctx, 0, 1, &viewport);
    pipe_color_union clear{};
    for (unsigned i = 0; i < 4; i++) clear.f[i] = desc.color_attachments[0].clear[i];
    unsigned mask = desc.color_attachments[0].load_action == 2 ? PIPE_CLEAR_COLOR0 : 0;
    if (depth && desc.depth_attachment.load_action == 2) mask |= PIPE_CLEAR_DEPTH;
    if (mask) ctx->clear(ctx, mask, ~0u, 0xff, nullptr, &clear, desc.depth_attachment.clear[0], 0);
    std::unordered_set<Buffer *> uploaded;
    auto upload = [&](const Ref<Buffer> &buffer) {
        check(buffer->device.get() == &dev, "Buffer belongs to another device");
        if (uploaded.insert(buffer.get()).second) buffer->upload();
    };
    for (auto &d : draws) {
        check(d.pipeline && d.pipeline->device.get() == &dev, "Invalid pipeline binding");
        auto &p = *d.pipeline;
        check(p.color == color->desc.pixel_format && p.depth == (depth ? depth->desc.pixel_format : 0),
              "Pipeline format mismatch");
        Bound state{ctx};
        pipe_blend_state blend{};
        blend.rt[0].colormask = 15;
        state.blend = ctx->create_blend_state(ctx, &blend);
        pipe_rasterizer_state raster{};
        raster.half_pixel_center = raster.depth_clip_near = raster.depth_clip_far = raster.clip_halfz = 1;
        raster.cull_face = d.cull;
        raster.line_width = raster.point_size = 1;
        state.raster = ctx->create_rasterizer_state(ctx, &raster);
        pipe_depth_stencil_alpha_state z{};
        if (d.depth && depth) {
            z.depth_enabled = true;
            z.depth_writemask = d.depth->write;
            z.depth_func = d.depth->compare;
        }
        state.depth = ctx->create_depth_stencil_alpha_state(ctx, &z);
        check(state.blend && state.raster && state.depth, "Cannot create render state");
        ctx->bind_blend_state(ctx, state.blend);
        ctx->bind_rasterizer_state(ctx, state.raster);
        ctx->bind_depth_stencil_alpha_state(ctx, state.depth);
        ctx->bind_vs_state(ctx, p.vs);
        ctx->bind_fs_state(ctx, p.fs);
        ctx->bind_vertex_elements_state(ctx, p.elements);
        pipe_vertex_buffer streams[16]{};
        unsigned count = 0;
        for (unsigned i = 0; i < 16; ++i) {
            if (p.vertexMask & (1u << i)) {
                auto &v = d.vertex[i];
                check(v.buffer && v.offset < v.buffer->bytes.size(), "Missing vertex stream");
                upload(v.buffer);
                streams[i].buffer.resource = v.buffer->res;
                streams[i].buffer_offset = v.offset;
                count = i + 1;
            }
            for (auto stage : stages) {
                auto &use = stage == MESA_SHADER_VERTEX ? p.link.vertex : p.link.fragment;
                if (!(use.buffers & (1u << i))) continue;
                auto &v = stage == MESA_SHADER_VERTEX ? d.vertex[i] : d.fragment[i];
                check(v.buffer && v.offset < v.buffer->bytes.size(), "Missing shader buffer");
                upload(v.buffer);
                bool constants = use.constants;
                unsigned size = unsigned(v.buffer->bytes.size() - v.offset);
                if (constants) {
                    // A constant buffer must start aligned. Bind at most the
                    // largest one the GPU reads; a shader reading past it on
                    // such a GPU is outside this provider's scope.
                    auto &caps = dev.screen->caps;
                    check(v.offset % std::max(1u, caps.constant_buffer_offset_alignment) == 0,
                          "Buffer offset is not aligned for a constant buffer");
                    pipe_constant_buffer buf{};
                    buf.buffer = v.buffer->res;
                    buf.buffer_offset = unsigned(v.offset);
                    buf.buffer_size = std::min(size, caps.max_constant_buffer_size);
                    ctx->set_constant_buffer(ctx, stage, i + 1, &buf);
                } else {
                    pipe_shader_buffer buf{v.buffer->res, unsigned(v.offset), size};
                    ctx->set_shader_buffers(ctx, stage, i, 1, &buf, 0);
                }
            }
        }
        for (unsigned s = 0; s < 2; ++s) {
            auto &use = s ? p.link.fragment : p.link.vertex;
            std::vector<pipe_sampler_view *> views;
            pipe_format format = PIPE_FORMAT_NONE;
            for (unsigned index : use.textures) {
                auto t = d.textures[s][index];
                check(t && t->device.get() == &dev, "Missing texture");
                check(t.get() != color.get() && t.get() != depth.get(), "A texture is also an attachment");
                pipe_sampler_view tmpl{};
                u_sampler_view_default_template(&tmpl, t->res, t->res->format);
                auto *view = ctx->create_sampler_view(ctx, t->res, &tmpl);
                if (!view) for (auto *made : views) pipe_sampler_view_reference(&made, nullptr);
                check(view, "Cannot create texture view");
                views.push_back(view);
                format = t->res->format;
            }
            if (!views.empty()) {
                state.views[s] = views.size();
                ctx->set_sampler_views(ctx, stages[s], 0, views.size(), 0, views.data());
                for (auto *view : views) pipe_sampler_view_reference(&view, nullptr);
            }
            for (auto &sampler : use.samplers) {
                auto *desc = &sampler.state;
                if (sampler.index >= 0) {
                    auto bound = d.samplers[s][sampler.index];
                    check(bool(bound), "Missing sampler state");
                    desc = &bound->desc;
                }
                // The border colour follows the view's format on some GPUs;
                // the three Metal colours read the same in every channel order
                // these formats have.
                auto info = samplerState(dev.screen, *desc, sampler.compare, format);
                state.samplers[s].push_back(ctx->create_sampler_state(ctx, &info));
                check(state.samplers[s].back(), "Cannot create sampler");
            }
            if (!state.samplers[s].empty())
                ctx->bind_sampler_states(ctx, stages[s], 0, state.samplers[s].size(), state.samplers[s].data());
        }
        ctx->set_vertex_buffers(ctx, count, streams);
        pipe_draw_info info;
        util_draw_init_info_with_mode(&info, MESA_PRIM_TRIANGLES);
        if (d.indices) {
            upload(d.indices);
            info.index_size = d.indexSize;
            info.index.resource = d.indices->res;
        }
        pipe_draw_start_count_bias draw{d.start, d.count, 0};
        ctx->draw_vbo(ctx, &info, 0, nullptr, &draw, 1);
    }
}
template<class F> bool encode(H handle, Err e, F fn) {
    return checked(e, [&] {
        auto encoder = get<Encoder>(handle);
        check(bool(encoder->pass), "Expected render encoder");
        fn(*encoder);
        return true;
    });
}
bool finish(H h, Err e) {
    std::unique_ptr<Ref<Encoder>> owner(static_cast<Ref<Encoder> *>(h));
    return checked(e, [&] {
        auto encoder = get<Encoder>(h);
        if (encoder->pass)
            encoder->command->steps.emplace_back([pass = encoder->pass](Device &dev) { pass->run(dev); });
        return true;
    });
}
TKPMetalOperations operations() {
    TKPMetalOperations o{};
    o.string_free = [](char *s) { free(s); };
    o.device_name = [](H h) -> const char * {
        auto *s = get<Device>(h)->screen;
        return s->get_name(s);
    };
    o.device_properties_get = [](H h, TKPMetal_device_properties *props) {
        *props = {};
        auto d = get<Device>(h);
        props->device_id = d->id;
        props->vendor_id = d->vendor;
        props->registry_id = (uint64_t(props->vendor_id) << 32) | d->id;
        props->kind = d->id ? 1 : 3;
        props->has_unified_memory = true;
        props->max_buffer_length = 256u << 20;
    };
    o.device_supports_texture_sample_count = [](H, uint64_t n) -> int { return n == 1; };
    o.device_release = drop<Device>;
    o.device_new_buffer = [](H h, const void *data, uint64_t n, uint64_t opts, Err e) {
        return checked(e, [&] {
            check((opts & 0xf0) == 0, "Only shared buffers are supported");
            return own(std::make_shared<Buffer>(get<Device>(h), data, n));
        });
    };
    o.buffer_contents = [](H h) -> H { return get<Buffer>(h)->bytes.data(); };
    o.buffer_length = [](H h) -> uint64_t { return get<Buffer>(h)->bytes.size(); };
    o.buffer_release = drop<Buffer>;
    o.device_new_texture = [](H h, const TKPMetal_texture_descriptor *desc, Err e) {
        return checked(e, [&] { return own(std::make_shared<Texture>(get<Device>(h), *desc)); });
    };
    o.texture_descriptor_get = [](H h, TKPMetal_texture_descriptor *p) { *p = get<Texture>(h)->desc; };
    o.texture_release = drop<Texture>;
    o.texture_get_bytes = [](H h, void *dst, size_t n, uint64_t row, uint64_t, TKPMetalRegion r,
                             uint64_t level, uint64_t slice, Err e) {
        return checked(e, [&] { get<Texture>(h)->transfer(r, level, slice, dst, n, row, false); return true; });
    };
    o.texture_replace_region = [](H h, TKPMetalRegion r, uint64_t level, uint64_t slice, const void *data,
                                  size_t n, uint64_t row, uint64_t, Err e) {
        return checked(e, [&] {
            get<Texture>(h)->transfer(r, level, slice, const_cast<void *>(data), n, row, true);
            return true;
        });
    };
    o.device_new_library_with_data = [](H, const void *data, size_t n, Err e) {
        return checked(e, [&] { return own(std::make_shared<Library>(readLibrary(data, n))); });
    };
    o.library_release = drop<Library>;
    o.library_new_function_with_name = [](H h, const char *name, Err e) {
        return checked(e, [&] {
            auto library = get<Library>(h);
            for (auto &function : *library)
                if (name && name == function.name) return own(Ref<Function>(library, &function));
            throw std::runtime_error("Unknown graphics function");
        });
    };
    o.function_release = drop<Function>;
    o.device_new_render_pipeline_state = [](H h, const TKPMetal_render_pipeline_descriptor *desc, Err e) {
        return checked(e, [&] { return own(std::make_shared<Pipeline>(get<Device>(h), *desc)); });
    };
    o.render_pipeline_release = drop<Pipeline>;
    o.device_new_depth_stencil_state = [](H, const TKPMetal_depth_stencil_descriptor *d, Err e) {
        return checked(e, [&] {
            check(d->depth_compare_function < 8, "Invalid depth compare function");
            return own(std::make_shared<Depth>(Depth{d->depth_compare_function, d->depth_write_enabled}));
        });
    };
    o.depth_stencil_state_release = drop<Depth>;
    o.device_new_command_queue = [](H h, Err e) {
        return checked(e, [&] { return own(get<Device>(h)); });
    };
    o.command_queue_release = drop<Device>;
    o.command_queue_command_buffer = [](H h, Err e) {
        return checked(e, [&] { return own(std::make_shared<Command>(get<Device>(h))); });
    };
    o.command_buffer_release = drop<Command>;
    o.command_buffer_status = [](H h) { return get<Command>(h)->status.load(); };
    o.command_buffer_error = [](H h) -> char * {
        auto c = get<Command>(h);
        return c->status == 5 ? strdup(c->error.c_str()) : nullptr;
    };
    o.command_buffer_commit = [](H h, Err e) {
        return checked(e, [&] {
            auto c = get<Command>(h);
            std::lock_guard guard(c->device->mutex);
            check(!c->status && !c->encoding, "Command buffer unavailable");
            c->status = 3;
            try {
                for (auto &step : c->steps) step(*c->device);
                c->device->wait();
                c->status = 4;
            } catch (const std::exception &why) {
                c->error = why.what();
                c->status = 5;
                throw;
            }
            return true;
        });
    };
    o.command_buffer_wait_until_completed = [](H h, Err e) {
        return checked(e, [&] {
            auto c = get<Command>(h);
            std::lock_guard guard(c->device->mutex);
            check(c->status == 4, "Command did not complete");
            return true;
        });
    };
    o.command_buffer_wait_until_scheduled = o.command_buffer_wait_until_completed;
    o.command_buffer_render_command_encoder = [](H h, const TKPMetal_render_pass_descriptor *d, Err e) {
        return checked(e, [&] {
            auto encoder = std::make_shared<Encoder>(get<Command>(h));
            encoder->pass = std::make_shared<Pass>(*d);
            return own(encoder);
        });
    };
    o.render_encoder_release = drop<Encoder>;
    o.render_encoder_end = finish;
    o.render_encoder_set_render_pipeline_state = [](H h, H state, Err e) {
        return encode(h, e, [&](Encoder &enc) { enc.state.pipeline = get<Pipeline>(state); });
    };
    o.render_encoder_set_depth_stencil_state = [](H h, H state, Err e) {
        return encode(h, e, [&](Encoder &enc) { enc.state.depth = state ? get<Depth>(state) : nullptr; });
    };
    o.render_encoder_set_cull_mode = [](H h, uint32_t mode, Err e) {
        return encode(h, e, [&](Encoder &enc) { check(mode <= 2, "Invalid cull mode"); enc.state.cull = mode; });
    };
    o.render_encoder_set_vertex_buffer = [](H h, H b, uint64_t off, uint32_t i, Err e) {
        return encode(h, e, [&](Encoder &enc) { enc.state.vertex.at(i) = {b ? get<Buffer>(b) : nullptr, off}; });
    };
    o.render_encoder_set_fragment_buffer = [](H h, H b, uint64_t off, uint32_t i, Err e) {
        return encode(h, e, [&](Encoder &enc) { enc.state.fragment.at(i) = {b ? get<Buffer>(b) : nullptr, off}; });
    };
    o.render_encoder_set_vertex_bytes = [](H h, const void *bytes, size_t n, uint32_t i, Err e) {
        return encode(h, e, [&](Encoder &enc) {
            enc.state.vertex.at(i) = {std::make_shared<Buffer>(enc.command->device, bytes, n), 0};
        });
    };
    o.device_new_sampler_state = [](H, const TKPMetal_sampler_descriptor *d, Err e) {
        return checked(e, [&] {
            check(d, "Missing sampler descriptor");
            validate(*d);
            return own(std::make_shared<SamplerState>(SamplerState{*d}));
        });
    };
    o.sampler_state_release = drop<SamplerState>;
    o.render_encoder_set_vertex_texture = [](H h, H t, uint32_t i, Err e) {
        return encode(h, e, [&](Encoder &enc) { enc.state.textures[0].at(i) = t ? get<Texture>(t) : nullptr; });
    };
    o.render_encoder_set_fragment_texture = [](H h, H t, uint32_t i, Err e) {
        return encode(h, e, [&](Encoder &enc) { enc.state.textures[1].at(i) = t ? get<Texture>(t) : nullptr; });
    };
    o.render_encoder_set_vertex_sampler_state = [](H h, H st, uint32_t i, Err e) {
        return encode(h, e, [&](Encoder &enc) { enc.state.samplers[0].at(i) = st ? get<SamplerState>(st) : nullptr; });
    };
    o.render_encoder_set_fragment_sampler_state = [](H h, H st, uint32_t i, Err e) {
        return encode(h, e, [&](Encoder &enc) { enc.state.samplers[1].at(i) = st ? get<SamplerState>(st) : nullptr; });
    };
    o.render_encoder_draw_primitives = [](H h, uint64_t type, uint32_t start, uint32_t count,
                                          uint32_t instances, uint32_t base, Err e) {
        return encode(h, e, [&](Encoder &enc) {
            check(type == 3 && instances == 1 && !base, "Expected non-instanced triangles");
            auto d = enc.state;
            d.start = start; d.count = count;
            enc.pass->draws.push_back(std::move(d));
        });
    };
    o.render_encoder_draw_indexed_primitives = [](H h, uint64_t type, uint32_t count, uint32_t kind, H b,
        uint64_t offset, uint32_t instances, int32_t base, uint32_t first, Err e) {
        return encode(h, e, [&](Encoder &enc) {
            check(type == 3 && instances == 1 && !base && !first && kind < 2, "Unsupported indexed draw");
            auto d = enc.state;
            d.indices = get<Buffer>(b);
            d.indexSize = kind ? 4 : 2;
            check(offset % d.indexSize == 0 && offset <= d.indices->bytes.size() &&
                  count <= (d.indices->bytes.size() - offset) / d.indexSize, "Invalid index range");
            d.start = offset / d.indexSize; d.count = count;
            enc.pass->draws.push_back(std::move(d));
        });
    };
    o.command_buffer_blit_command_encoder = [](H h, Err e) {
        return checked(e, [&] { return own(std::make_shared<Encoder>(get<Command>(h))); });
    };
    o.blit_encoder_release = drop<Encoder>;
    o.blit_encoder_end = finish;
    o.blit_encoder_fill_buffer = [](H h, H b, uint64_t off, uint64_t n, uint8_t v, Err e) {
        return checked(e, [&] {
            auto buffer = get<Buffer>(b);
            check(off <= buffer->bytes.size() && n <= buffer->bytes.size() - off, "Invalid fill range");
            get<Encoder>(h)->command->steps.emplace_back([=](Device &dev) {
                memset(buffer->bytes.data() + off, v, n);
                buffer->upload();
                uint32_t pattern = uint32_t(v) * 0x01010101;
                if (n && dev.ctx->clear_buffer && !(off % 4) && !(n % 4))
                    dev.ctx->clear_buffer(dev.ctx, buffer->res, off, n, &pattern, 4);
            });
            return true;
        });
    };
    return o;
}
}

extern "C" __attribute__((visibility("default")))
TKPStatus TKPMetalOpenDevice(uint32_t version, size_t index, TKPMetalDevice *out) {
    if (!out) return kTKPStatusInvalid;
    *out = {};
    if (version != kTKPMetalVersion) return kTKPStatusUnsupported;
    static const auto table = Gallium::operations();
    try {
        auto device = std::make_shared<Gallium::Device>(index);
        out->handle = Gallium::own(device);
        out->operations = &table;
        out->backend = kTKPMetalNative;
        return kTKPStatusSuccess;
    } catch (...) { return kTKPStatusUnavailable; }
}
