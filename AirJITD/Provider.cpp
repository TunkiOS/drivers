// Link to PureDarwin's libmetal-pd.a (IndiumPD), never upstream Indium's
// Vulkan implementation. Each opaque PAL handle owns one shared reference.
#include "TKPMetal.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <indium/indium.hpp>

namespace {
using namespace Indium;
using H = TKPMetal_handle;
using Error = TKPMetal_error;
template<class T> using Ref = std::shared_ptr<T>;
template<class T> Ref<T> get(H h) {
    return h ? *static_cast<Ref<T> *>(h) : nullptr;
}
template<class T> H own(Ref<T> v) {
    if (!v) throw std::runtime_error("IndiumPD returned no object");
    return new Ref<T>(std::move(v));
}
template<class T> void drop(H h) { delete static_cast<Ref<T> *>(h); }

template<class F> auto checked(Error error, F f) noexcept -> decltype(f()) {
    try { return f(); }
    catch (const std::exception &e) { if (error) *error = strdup(e.what()); }
    catch (...) { if (error) *error = strdup("IndiumPD failure"); }
    return {};
}
template<class T> bool end(H h, Error error) {
    std::unique_ptr<Ref<T>> encoder(static_cast<Ref<T> *>(h));
    return checked(error, [&] { (*encoder)->endEncoding(); return true; });
}

struct Submission {
    Ref<CommandBuffer> buffer;
    Ref<std::atomic<uint32_t>> status = std::make_shared<std::atomic<uint32_t>>(0);
    explicit Submission(Ref<CommandBuffer> b): buffer(std::move(b)) {
        if (!buffer) throw std::runtime_error("No command buffer");
        buffer->addScheduledHandler([s = status](auto) { *s = 3; });
        buffer->addCompletedHandler([s = status](auto) { *s = 4; });
    }
};
Submission &submission(H h) { return *static_cast<Submission *>(h); }

RenderPipelineDescriptor pipeline(const TKPMetal_render_pipeline_descriptor &src) {
    RenderPipelineDescriptor d{};
    d.vertexFunction = get<Function>(src.vertex_function);
    d.fragmentFunction = get<Function>(src.fragment_function);
    d.rasterSampleCount = src.raster_sample_count;
    d.rasterizationEnabled = src.rasterization_enabled;
    d.depthAttachmentPixelFormat = PixelFormat(src.depth_attachment_pixel_format);
    if (src.stencil_attachment_pixel_format || src.alpha_to_coverage_enabled ||
        src.alpha_to_one_enabled || src.input_primitive_topology || d.rasterSampleCount != 1)
        throw std::runtime_error("Unsupported pipeline state");
    if (src.has_vertex_descriptor) {
        auto &v = d.vertexDescriptor.emplace();
        for (size_t i = 0; i < 31; ++i) {
            const auto &a = src.attributes[i];
            const auto &l = src.layouts[i];
            if (a.format) v.attributes[i] = {VertexFormat(a.format), a.offset, a.buffer_index};
            if (l.stride) v.layouts[i] = {l.stride, VertexStepFunction(l.step_function), l.step_rate};
        }
    }
    for (size_t i = 0; i < 8; ++i) {
        const auto &a = src.color_attachments[i];
        if (!a.pixel_format) continue;
        if (i || a.blending_enabled) throw std::runtime_error("Expected one unblended color attachment");
        auto &color = d.colorAttachments.emplace_back();
        color.pixelFormat = PixelFormat(a.pixel_format);
        color.writeMask = ColorWriteMask(a.write_mask);
    }
    return d;
}

void attachment(RenderPassAttachmentDescriptor &d, const TKPMetal_pass_attachment &a) {
    if (a.resolve_texture) throw std::runtime_error("Resolve unavailable");
    d.texture = get<Texture>(a.texture);
    d.level = a.level;
    d.slice = a.slice;
    d.depthPlane = a.depth_plane;
    d.loadAction = LoadAction(a.load_action);
    d.storeAction = StoreAction(a.store_action);
}
RenderPassDescriptor pass(const TKPMetal_render_pass_descriptor &src) {
    RenderPassDescriptor d{};
    if (src.stencil_attachment.texture || src.visibility_result_buffer || src.default_raster_sample_count > 1)
        throw std::runtime_error("Unsupported render pass");
    for (size_t i = 1; i < 8; ++i)
        if (src.color_attachments[i].texture) throw std::runtime_error("Multiple targets unavailable");
    const auto &color = src.color_attachments[0];
    if (color.texture) {
        auto &c = d.colorAttachments.emplace_back();
        attachment(c, color);
        c.clearColor = {color.clear[0], color.clear[1], color.clear[2], color.clear[3]};
    }
    if (src.depth_attachment.texture) {
        auto &z = d.depthAttachment.emplace();
        attachment(z, src.depth_attachment);
        z.clearDepth = src.depth_attachment.clear[0];
    }
    d.renderTargetWidth = src.render_target_width;
    d.renderTargetHeight = src.render_target_height;
    d.renderTargetArrayLength = src.render_target_array_length;
    d.defaultRasterSampleCount = src.default_raster_sample_count;
    return d;
}

// Temple textures and the QuartzCore readback path use four-byte pixels.
// Check all extents before IndiumPD can address the shared resource arena.
Region region2D(const Ref<Texture> &t, TKPMetalRegion r, uint64_t level, uint64_t slice,
                uint64_t pitch, size_t length) {
    auto format = unsigned(t->pixelFormat());
    if ((format != 70 && format != 71 && format != 80 && format != 81) ||
        slice || level >= t->mipmapLevelCount() || level >= 32 ||
        r.origin.z || r.size.depth != 1 || !r.size.width || !r.size.height)
        throw std::runtime_error("Unsupported texture transfer");
    auto w = std::max<size_t>(1, t->width() >> level);
    auto h = std::max<size_t>(1, t->height() >> level);
    if (r.origin.x >= w || r.origin.y >= h || r.size.width > w - r.origin.x ||
        r.size.height > h - r.origin.y || pitch < r.size.width * 4 ||
        pitch > length / r.size.height || length > (256u << 20))
        throw std::runtime_error("Invalid texture range");
    return {{r.origin.x, r.origin.y, 0}, {r.size.width, r.size.height, 1}};
}

TKPMetalOperations operations() {
    TKPMetalOperations o{};
    o.string_free = [](char *p) { free(p); };
    o.device_release = drop<Device>;
    o.device_name = [](H) { return "PureDarwin airjitd executor"; };
    o.device_properties_get = [](H, TKPMetal_device_properties *p) {
        *p = {};
        p->kind = 4;
        p->has_unified_memory = true;
        p->max_buffer_length = 256u << 20; // conservative per-allocation limit
    };
    o.device_supports_texture_sample_count = [](H, uint64_t count) -> int { return count == 1; };
    o.device_new_buffer = [](H h, const void *data, uint64_t n, uint64_t opts, Error e) {
        return checked(e, [&] {
            if (!n || n > (256u << 20)) throw std::runtime_error("Invalid buffer length");
            auto device = get<Device>(h);
            return own(data ? device->newBuffer(data, n, ResourceOptions(opts))
                            : device->newBuffer(n, ResourceOptions(opts)));
        });
    };
    o.buffer_release = drop<Buffer>;
    o.buffer_length = [](H h) -> uint64_t { return get<Buffer>(h)->length(); };
    o.buffer_contents = [](H h) { return get<Buffer>(h)->contents(); };
    o.buffer_did_modify_range = [](H h, uint64_t offset, uint64_t n, Error e) {
        return checked(e, [&] { get<Buffer>(h)->didModifyRange({offset, n}); return true; });
    };
    o.device_new_library_with_data = [](H h, const void *bytes, size_t size, Error e) {
        return checked(e, [&] { return own(get<Device>(h)->newLibrary(bytes, size)); });
    };
    o.library_release = drop<Library>;
    o.library_new_function_with_name = [](H h, const char *name, Error e) {
        return checked(e, [&] { return own(get<Library>(h)->newFunction(name)); });
    };
    o.function_release = drop<Function>;
    o.device_new_render_pipeline_state = [](H h, const TKPMetal_render_pipeline_descriptor *p, Error e) {
        return checked(e, [&] { return own(get<Device>(h)->newRenderPipelineState(pipeline(*p))); });
    };
    o.render_pipeline_release = drop<RenderPipelineState>;
    o.device_new_depth_stencil_state = [](H h, const TKPMetal_depth_stencil_descriptor *p, Error e) {
        return checked(e, [&] {
            DepthStencilDescriptor d{};
            d.depthCompareFunction = CompareFunction(p->depth_compare_function);
            d.depthWriteEnabled = p->depth_write_enabled;
            return own(get<Device>(h)->newDepthStencilState(d));
        });
    };
    o.depth_stencil_state_release = drop<DepthStencilState>;
    o.device_new_texture = [](H h, const TKPMetal_texture_descriptor *p, Error e) {
        return checked(e, [&] {
            if (p->texture_type != 2 || p->sample_count != 1 || p->depth != 1 || p->array_length != 1 ||
                !p->width || !p->height || p->width > 8192 || p->height > 8192 ||
                !p->mipmap_level_count || p->mipmap_level_count > 14 ||
                (p->pixel_format != 70 && p->pixel_format != 71 && p->pixel_format != 80 &&
                 p->pixel_format != 81 && p->pixel_format != 252))
                throw std::runtime_error("Expected single-sample 2D texture");
            TextureDescriptor d{};
            d.pixelFormat = PixelFormat(p->pixel_format);
            d.width = p->width;
            d.height = p->height;
            d.mipmapLevelCount = p->mipmap_level_count;
            d.usage = TextureUsage(p->usage);
            d.resourceOptions = ResourceOptions(p->resource_options);
            return own(get<Device>(h)->newTexture(d));
        });
    };
    o.texture_release = drop<Texture>;
    o.texture_replace_region = [](H h, TKPMetalRegion r, uint64_t level, uint64_t slice,
                                  const void *src, size_t n, uint64_t pitch, uint64_t, Error e) {
        return checked(e, [&] {
            auto t = get<Texture>(h);
            if (!src) throw std::runtime_error("Missing texture source");
            t->replaceRegion(region2D(t, r, level, slice, pitch, n), level, src, pitch);
            return true;
        });
    };
    o.texture_get_bytes = [](H h, void *dst, size_t n, uint64_t pitch, uint64_t,
                             TKPMetalRegion r, uint64_t level, uint64_t slice, Error e) {
        return checked(e, [&] {
            auto t = get<Texture>(h);
            auto region = region2D(t, r, level, slice, pitch, n);
            auto staging = t->device()->newBuffer(n, ResourceOptions(0));
            auto queue = t->device()->newCommandQueue();
            if (!dst || !staging || !queue) throw std::runtime_error("Cannot stage texture");
            auto cmd = queue->commandBuffer();
            if (!cmd) throw std::runtime_error("No readback command buffer");
            auto blit = cmd->blitCommandEncoder();
            if (!blit) throw std::runtime_error("No readback encoder");
            blit->copy(t, slice, level, region.origin, region.size, staging, 0, pitch, n);
            blit->endEncoding();
            cmd->commit();
            cmd->waitUntilCompleted();
            for (size_t y = 0; y < r.size.height; ++y)
                memcpy(static_cast<char *>(dst) + y * pitch,
                       static_cast<char *>(staging->contents()) + y * pitch, r.size.width * 4);
            return true;
        });
    };
    o.device_new_command_queue = [](H h, Error e) {
        return checked(e, [&] { return own(get<Device>(h)->newCommandQueue()); });
    };
    o.command_queue_release = drop<CommandQueue>;
    o.command_queue_command_buffer = [](H h, Error e) {
        return checked(e, [&]() -> H { return new Submission(get<CommandQueue>(h)->commandBuffer()); });
    };
    o.command_buffer_release = [](H h) { delete static_cast<Submission *>(h); };
    o.command_buffer_commit = [](H h, Error e) {
        return checked(e, [&] {
            auto &s = submission(h);
            uint32_t initial = 0;
            if (!s.status->compare_exchange_strong(initial, 2)) throw std::runtime_error("Already committed");
            s.buffer->commit();
            return true;
        });
    };
    o.command_buffer_status = [](H h) { return submission(h).status->load(); };
    o.command_buffer_wait_until_completed = [](H h, Error e) {
        return checked(e, [&] { submission(h).buffer->waitUntilCompleted(); return true; });
    };
    o.command_buffer_blit_command_encoder = [](H h, Error e) {
        return checked(e, [&] { return own(submission(h).buffer->blitCommandEncoder()); });
    };
    o.blit_encoder_release = drop<BlitCommandEncoder>;
    o.blit_encoder_end = end<BlitCommandEncoder>;
    o.blit_encoder_fill_buffer = [](H h, H b, uint64_t offset, uint64_t n, uint8_t value, Error e) {
        return checked(e, [&] { get<BlitCommandEncoder>(h)->fillBuffer(get<Buffer>(b), {offset, n}, value); return true; });
    };
    o.command_buffer_render_command_encoder = [](H h, const TKPMetal_render_pass_descriptor *p, Error e) {
        return checked(e, [&] { return own(submission(h).buffer->renderCommandEncoder(pass(*p))); });
    };
    o.render_encoder_release = drop<RenderCommandEncoder>;
    o.render_encoder_end = end<RenderCommandEncoder>;
    o.render_encoder_set_render_pipeline_state = [](H h, H state, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->setRenderPipelineState(get<RenderPipelineState>(state));
            return true;
        });
    };
    o.render_encoder_set_depth_stencil_state = [](H h, H state, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->setDepthStencilState(get<DepthStencilState>(state));
            return true;
        });
    };
    o.render_encoder_set_vertex_bytes = [](H h, const void *bytes, size_t n, uint32_t index, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->setVertexBytes(bytes, n, index);
            return true;
        });
    };
    o.render_encoder_set_vertex_buffer = [](H h, H b, uint64_t off, uint32_t index, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->setVertexBuffer(get<Buffer>(b), off, index);
            return true;
        });
    };
    o.render_encoder_set_fragment_buffer = [](H h, H b, uint64_t off, uint32_t index, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->setFragmentBuffer(get<Buffer>(b), off, index);
            return true;
        });
    };
    o.render_encoder_set_fragment_texture = [](H h, H t, uint32_t index, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->setFragmentTexture(get<Texture>(t), index);
            return true;
        });
    };
    o.render_encoder_set_cull_mode = [](H h, uint32_t mode, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->setCullMode(CullMode(mode));
            return true;
        });
    };
    o.render_encoder_draw_primitives = [](H h, uint64_t type, uint32_t start, uint32_t count, uint32_t instances, uint32_t first, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->drawPrimitives(PrimitiveType(type), start, count, instances, first);
            return true;
        });
    };
    o.render_encoder_draw_indexed_primitives = [](H h, uint64_t type, uint32_t count, uint32_t kind, H b, uint64_t off, uint32_t instances, int32_t base, uint32_t first, Error e) {
        return checked(e, [&] {
            get<RenderCommandEncoder>(h)->drawIndexedPrimitives(PrimitiveType(type), count, IndexType(kind), get<Buffer>(b), off, instances, base, first);
            return true;
        });
    };
    return o;
}
}

extern "C" TKPStatus TKPMetalOpenDevice(uint32_t version, size_t index, TKPMetalDevice *out) {
    if (!out) return kTKPStatusInvalid;
    if (version != kTKPMetalVersion) return kTKPStatusUnsupported;
    if (index) return kTKPStatusUnavailable;
    static std::mutex lock;
    static const auto ops = operations();
    try {
        std::lock_guard<std::mutex> guard(lock);
        *out = {kTKPMetalAirJITD, &ops, own(Indium::createSystemDefaultDevice())};
        return kTKPStatusSuccess;
    } catch (...) { return kTKPStatusUnavailable; }
}
