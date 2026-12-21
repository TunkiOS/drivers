// Translate a read-only, straight-line AIR graphics entry point into Gallium NIR.
// Textures are 2D colour or depth textures; samplers are bound or constant.
// Binding indices and varying names come from AIR metadata, never shader names.
#include "Air.hpp"
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/MemoryBuffer.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <vector>
#include "pipe/p_screen.h"
#include "compiler/nir/nir_builder.h"
#include "util/half_float.h"

namespace Gallium {
namespace {
void require(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}
template<class T> T read(const uint8_t *data, size_t len, size_t offset) {
    require(offset <= len && sizeof(T) <= len - offset, "Truncated metallib");
    T result;
    memcpy(&result, data + offset, sizeof result);
    return result;
}
auto parse(const Function &fn, llvm::LLVMContext &context) {
    llvm::StringRef bytes(reinterpret_cast<const char *>(fn.bitcode.data()), fn.bitcode.size());
    auto module = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bytes, "AIR"), context);
    if (!module) throw std::runtime_error(llvm::toString(module.takeError()));
    require(!llvm::verifyModule(**module), "Invalid AIR module");
    return std::move(*module);
}
llvm::MDNode *metadata(llvm::Module &module, bool vertex) {
    auto *list = module.getNamedMetadata(vertex ? "air.vertex" : "air.fragment");
    if (!list || !list->getNumOperands()) return nullptr;
    require(list->getNumOperands() == 1, "Multiple entries in one AIR module");
    auto *node = list->getOperand(0);
    require(node && node->getNumOperands() >= 3, "Invalid AIR entry metadata");
    return node;
}
llvm::Metadata *field(llvm::MDNode *node, unsigned i) {
    require(node && node->getNumOperands() > i && node->getOperand(i), "Missing AIR metadata field");
    return node->getOperand(i).get();
}
std::string text(llvm::MDNode *node, unsigned i) {
    auto *s = llvm::dyn_cast<llvm::MDString>(field(node, i));
    return s ? s->getString().str() : "";
}
unsigned number(llvm::MDNode *node, unsigned i) {
    auto *n = llvm::mdconst::dyn_extract<llvm::ConstantInt>(field(node, i));
    require(n && n->getValue().getActiveBits() < 32, "Invalid AIR index");
    return n->getZExtValue();
}
unsigned location(llvm::MDNode *node) {
    for (unsigned i = 2; i < node->getNumOperands(); ++i)
        if (text(node, i) == "air.location_index") {
            auto index = number(node, i + 1);
            require(index < 16, "Unsupported binding index");
            return index;
        }
    throw std::runtime_error("Missing AIR binding");
}
llvm::Function *entry(llvm::MDNode *node) {
    auto *value = llvm::dyn_cast<llvm::ValueAsMetadata>(field(node, 0));
    auto *fn = value ? llvm::dyn_cast<llvm::Function>(value->getValue()) : nullptr;
    require(fn && fn->size() == 1, "Only single-block graphics shaders are supported");
    return fn;
}
unsigned width(llvm::Type *type) {
    auto *vec = llvm::dyn_cast<llvm::FixedVectorType>(type);
    unsigned count = vec ? vec->getNumElements() : 1;
    require(count && count <= 4, "Invalid vector length");
    return count;
}

// A constant sampler: two 64-bit words, the second zero. From bit 0: the s, t
// and r address modes (3 bits each), mag, min and mip filters (2 bits each),
// pixel coordinates, the comparison (4 bits), anisotropy - 1 (4 bits), the
// minimum and maximum LOD as binary16, then the border colour (2 bits).
TKPMetal_sampler_descriptor constantSampler(uint64_t word, uint64_t extra) {
    require(!extra && !(word >> 58), "Unsupported constant sampler");
    auto bits = [&](unsigned at, unsigned count) { return unsigned(word >> at) & ((1u << count) - 1); };
    // Zero clamps to the border colour, so transparent black is clamp to zero.
    auto address = [&](unsigned at) {
        static const uint32_t modes[] = {5, 0, 2, 3};
        unsigned mode = bits(at, 3);
        require(mode < 4, "Unsupported sampler address mode");
        return modes[mode];
    };
    TKPMetal_sampler_descriptor s{};
    s.s_address_mode = address(0);
    s.t_address_mode = address(3);
    s.r_address_mode = address(6);
    s.mag_filter = bits(9, 2);
    s.min_filter = bits(11, 2);
    s.mip_filter = bits(13, 2);
    require(s.mag_filter < 2 && s.min_filter < 2 && s.mip_filter < 3, "Unsupported sampler filter");
    s.normalized_coordinates = !bits(15, 1);
    // Metal's comparison order, from the shading language's none, less,
    // less_equal, greater, greater_equal, equal, not_equal, always and never.
    static const uint32_t compare[] = {0, 1, 3, 4, 6, 2, 5, 7, 0};
    require(bits(16, 4) < 9, "Unsupported sampler comparison");
    s.compare_function = compare[bits(16, 4)];
    s.max_anisotropy = bits(20, 4) + 1;
    s.lod_min_clamp = _mesa_half_to_float(uint16_t(bits(24, 16)));
    s.lod_max_clamp = _mesa_half_to_float(uint16_t(bits(40, 16)));
    s.border_color = bits(56, 2);
    require(s.border_color < 3, "Unsupported sampler border colour");
    return s;
}

class Lower {
    nir_builder b;
    llvm::Module &module;
    Link &link;
    bool vertex;
    pipe_screen *screen = nullptr;
    Stage *stage = nullptr;
    bool constants = false;
    unsigned maxConstantBuffers = 0;
    std::unordered_map<llvm::Value *, nir_def *> values;
    struct Texture { unsigned slot; bool depth; };
    std::unordered_map<llvm::Value *, Texture> textures;
    std::unordered_map<llvm::Value *, unsigned> samplerArguments;
    // What makes two Gallium sampler slots the same: the Metal index, or the
    // constant sampler's first word, and whether the slot compares.
    std::vector<std::tuple<int, uint64_t, bool>> samplerKeys;
    struct Pointer { unsigned index; nir_def *offset; };
    std::unordered_map<llvm::Value *, Pointer> pointers;
    std::vector<llvm::MDNode *> outputs;

    nir_def *get(llvm::Value *v) {
        if (auto it = values.find(v); it != values.end()) return it->second;
        auto *c = llvm::dyn_cast<llvm::Constant>(v);
        require(c, "Missing AIR expression");
        unsigned n = width(c->getType());
        if (llvm::isa<llvm::UndefValue>(c) || c->isNullValue())
            return nir_imm_zero(&b, n, 32);
        if (auto *f = llvm::dyn_cast<llvm::ConstantFP>(c))
            return nir_imm_float(&b, f->getValueAPF().convertToFloat());
        if (auto *i = llvm::dyn_cast<llvm::ConstantInt>(c))
            return nir_imm_int(&b, i->getValue().zextOrTrunc(32).getZExtValue());
        require(n > 1, "Unsupported AIR constant");
        nir_def *lanes[4];
        for (unsigned i = 0; i < n; i++) {
            auto *component = c->getAggregateElement(i);
            require(component, "Missing constant vector component");
            lanes[i] = get(component);
        }
        return nir_vec(&b, lanes, n);
    }
    nir_def *input(llvm::Argument &arg, int slot, unsigned driverIndex) {
        auto *var = nir_variable_create(b.shader, nir_var_shader_in, glsl_vector_type(GLSL_TYPE_FLOAT,
                                        width(arg.getType())), "input");
        var->data.location = slot;
        var->data.driver_location = driverIndex;
        if (!vertex) var->data.interpolation = INTERP_MODE_SMOOTH;
        b.shader->num_inputs = std::max<unsigned>(b.shader->num_inputs, driverIndex + 1);
        return nir_load_var(&b, var);
    }
    void arguments(llvm::Function &fn, llvm::MDNode *args) {
        require(args && args->getNumOperands() == fn.arg_size(), "Invalid AIR argument list");
        unsigned fsInput = 0;
        for (auto &arg : fn.args()) {
            auto *md = llvm::dyn_cast<llvm::MDNode>(field(args, arg.getArgNo()));
            require(number(md, 0) == arg.getArgNo(), "Invalid AIR argument order");
            if (arg.use_empty()) continue;
            auto kind = text(md, 1);
            if (kind == "air.vertex_id" && vertex) values[&arg] = nir_load_vertex_id(&b);
            else if (kind == "air.vertex_input" && vertex) {
                unsigned i = location(md);
                values[&arg] = input(arg, VERT_ATTRIB_GENERIC0 + i, i);
            } else if (kind == "air.fragment_input" && !vertex) {
                auto it = std::find(link.varying.begin(), link.varying.end(), text(md, 2));
                require(it != link.varying.end(), "Unmatched fragment input");
                values[&arg] = input(arg, VARYING_SLOT_VAR0 + (it - link.varying.begin()), fsInput++);
            } else if (kind == "air.buffer") {
                unsigned i = location(md);
                require(!constants || i + 1 < maxConstantBuffers, "Buffer index beyond the constant buffers");
                pointers[&arg] = {i, nir_imm_int(&b, 0)};
                stage->buffers |= 1u << i;
            } else if (kind == "air.texture") textures[&arg] = texture(md);
            else if (kind == "air.sampler") samplerArguments[&arg] = location(md);
            else throw std::runtime_error("Unsupported AIR argument " + kind);
        }
    }
    // A sampled or read 2D colour or depth texture of float or half lanes.
    Texture texture(llvm::MDNode *md) {
        std::string type;
        bool readable = false;
        for (unsigned i = 2; i < md->getNumOperands(); ++i) {
            auto key = text(md, i);
            if (key == "air.arg_type_name" && i + 1 < md->getNumOperands()) type = text(md, i + 1);
            if (key == "air.sample" || key == "air.read") readable = true;
            require(key != "air.write" && key != "air.read_write", "Texture writes are unsupported");
        }
        require(readable, "Expected a sampled or read texture");
        bool depth = type.starts_with("depth2d<");
        auto element = type.substr(type.find('<') + 1);
        require((depth || type.starts_with("texture2d<")) &&
                (element.starts_with("float,") || element.starts_with("float>") ||
                 (!depth && (element.starts_with("half,") || element.starts_with("half>")))),
                "Only 2D float textures are supported");
        unsigned index = location(md);
        auto &slots = stage->textures;
        auto it = std::find(slots.begin(), slots.end(), index);
        if (it == slots.end()) {
            require(slots.size() < screen->shader_caps[b.shader->info.stage].max_sampler_views,
                    "More textures than the GPU binds");
            it = slots.insert(slots.end(), index);
        }
        return {unsigned(it - slots.begin()), depth};
    }
    unsigned sampler(llvm::Value *value, bool compare) {
        Sampler s;
        s.compare = compare;
        uint64_t word = 0;
        if (auto it = samplerArguments.find(value); it != samplerArguments.end()) s.index = int(it->second);
        else {
            auto *state = llvm::dyn_cast<llvm::GlobalVariable>(value->stripPointerCasts());
            require(state && state->isConstant() && state->hasInitializer(),
                    "Expected a sampler argument or constant sampler");
            auto part = [&](unsigned i) {
                auto *c = llvm::dyn_cast_or_null<llvm::ConstantInt>(state->getInitializer()->getAggregateElement(i));
                require(c && c->getBitWidth() == 64, "Invalid sampler state");
                return c->getZExtValue();
            };
            word = part(0);
            s.state = constantSampler(word, part(1));
        }
        std::tuple<int, uint64_t, bool> key{s.index, word, compare};
        auto it = std::find(samplerKeys.begin(), samplerKeys.end(), key);
        if (it != samplerKeys.end()) return unsigned(it - samplerKeys.begin());
        require(samplerKeys.size() < screen->shader_caps[b.shader->info.stage].max_texture_samplers,
                "More samplers than the GPU binds");
        samplerKeys.push_back(key);
        stage->samplers.push_back(s);
        return unsigned(samplerKeys.size() - 1);
    }
    uint64_t literal(llvm::CallInst &op, unsigned i) {
        auto *c = llvm::dyn_cast<llvm::ConstantInt>(op.getArgOperand(i));
        require(c, "Expected a constant texture operand");
        return c->getZExtValue();
    }
    bool zero(llvm::CallInst &op, unsigned i) {
        auto *c = llvm::dyn_cast<llvm::Constant>(op.getArgOperand(i));
        return c && c->isNullValue();
    }
    // A constant texel offset, or null for none.
    nir_def *offset(llvm::CallInst &op, unsigned i, bool gather) {
        if (zero(op, i)) return nullptr;
        auto *c = llvm::dyn_cast<llvm::Constant>(op.getArgOperand(i));
        require(c, "Texel offsets must be constant");
        auto &caps = screen->caps;
        int low = gather ? caps.min_texture_gather_offset : caps.min_texel_offset;
        int high = gather ? caps.max_texture_gather_offset : caps.max_texel_offset;
        int lanes[2];
        for (unsigned j = 0; j < 2; j++) {
            auto *lane = llvm::dyn_cast_or_null<llvm::ConstantInt>(c->getAggregateElement(j));
            require(lane, "Texel offsets must be constant");
            lanes[j] = int(lane->getSExtValue());
            require(lanes[j] >= low && lanes[j] <= high, "Texel offset out of the GPU's range");
        }
        return nir_imm_ivec2(&b, lanes[0], lanes[1]);
    }
    struct Source { nir_tex_src_type type; nir_def *def; };
    nir_def *tex(nir_texop op, unsigned texture, unsigned samplerSlot, std::initializer_list<Source> sources,
                 bool shadow = false, unsigned component = 0) {
        std::vector<Source> used;
        for (auto &s : sources) if (s.def) used.push_back(s);
        auto *t = nir_tex_instr_create(b.shader, used.size());
        t->op = op;
        t->sampler_dim = GLSL_SAMPLER_DIM_2D;
        t->dest_type = nir_tex_instr_is_query(t) ? nir_type_int32 : nir_type_float32;
        t->texture_index = texture;
        t->sampler_index = samplerSlot;
        t->is_shadow = t->is_new_style_shadow = shadow;
        t->component = component;
        for (unsigned i = 0; i < used.size(); i++) {
            t->src[i] = nir_tex_src_for_ssa(used[i].type, used[i].def);
            if (used[i].type == nir_tex_src_coord) t->coord_components = used[i].def->num_components;
        }
        nir_def_init(&t->instr, &t->def, nir_tex_instr_dest_size(t), 32);
        nir_builder_instr_insert(&b, &t->instr);
        return &t->def;
    }
    nir_def *texturing(llvm::CallInst &op, const std::string &name) {
        auto image = [&](bool depth) {
            auto it = textures.find(op.getArgOperand(0));
            require(it != textures.end() && it->second.depth == depth, "Texture argument does not match the operation");
            return it->second.slot;
        };
        auto arg = [&](unsigned i) { return get(op.getArgOperand(i)); };
        // Lanes stay 32-bit; half results round through binary16.
        auto lanes = [&](nir_def *v) {
            if (name.ends_with(".v4f16")) return nir_f2f32(&b, nir_f2f16(&b, v));
            require(name.ends_with(".v4f32") || name.ends_with(".f32"), "Only float texture results are supported");
            return v;
        };
        bool color = name.starts_with("air.sample_texture_2d.");
        bool compare = name.starts_with("air.sample_compare_depth_2d.");
        if (color || compare || name.starts_with("air.sample_depth_2d.")) {
            // Depth forms carry a word after the sampler, and a comparison its
            // reference after the coordinate. Then come a flag, the offset,
            // whether the next float is a level or a bias, that float, the
            // LOD clamp and a final word.
            unsigned coord = color ? 2 : 3, at = coord + 1 + compare;
            require(op.arg_size() == at + 6, "Invalid sample operation");
            require(color || literal(op, 2) == 1, "Unsupported depth sample");
            require(literal(op, at) == 1 && zero(op, at + 4) && literal(op, at + 5) == 0,
                    "Unsupported sample options");
            unsigned slot = image(!color);
            nir_def *level = nullptr, *bias = nullptr;
            if (literal(op, at + 2)) level = arg(at + 3);
            else if (!zero(op, at + 3)) bias = arg(at + 3);
            require(!vertex || level, "A vertex function must sample at an explicit level");
            auto *v = tex(level ? nir_texop_txl : bias ? nir_texop_txb : nir_texop_tex, slot,
                          sampler(op.getArgOperand(1), compare),
                          {{nir_tex_src_coord, arg(coord)}, {nir_tex_src_offset, offset(op, at + 1, false)},
                           {nir_tex_src_lod, level}, {nir_tex_src_bias, bias},
                           {nir_tex_src_comparator, compare ? arg(coord + 1) : nullptr}}, compare);
            return lanes(color || compare ? v : nir_channel(&b, v, 0));
        }
        if (name.starts_with("air.sample_texture_2d_grad.")) {
            require(op.arg_size() == 9 && zero(op, 5) && literal(op, 6) == 1 && literal(op, 8) == 0,
                    "Unsupported gradient sample");
            return lanes(tex(nir_texop_txd, image(false), sampler(op.getArgOperand(1), false),
                             {{nir_tex_src_coord, arg(2)}, {nir_tex_src_ddx, arg(3)}, {nir_tex_src_ddy, arg(4)},
                              {nir_tex_src_offset, offset(op, 7, false)}}));
        }
        if (name.starts_with("air.read_texture_2d.")) {
            // Older compilers pass the texture, coordinate, level and a final
            // word. Newer ones add the read sampler and an offset.
            bool sampled = op.arg_size() == 6;
            unsigned coord = sampled ? 2 : 1;
            require((sampled || op.arg_size() == 4) && (!sampled || zero(op, 3)) &&
                    literal(op, op.arg_size() - 1) == 0, "Unsupported texture read");
            return lanes(tex(nir_texop_txf, image(false), 0,
                             {{nir_tex_src_coord, arg(coord)}, {nir_tex_src_lod, arg(op.arg_size() - 2)}}));
        }
        if (name.starts_with("air.gather_texture_2d.")) {
            require(screen->caps.max_texture_gather_components, "The GPU cannot gather texels");
            require(op.arg_size() == 7 && literal(op, 3) == 1 && literal(op, 5) < 4 && literal(op, 6) == 0,
                    "Unsupported texture gather");
            return lanes(tex(nir_texop_tg4, image(false), sampler(op.getArgOperand(1), false),
                             {{nir_tex_src_coord, arg(2)}, {nir_tex_src_offset, offset(op, 4, true)}},
                             false, unsigned(literal(op, 5))));
        }
        for (const char *depth : {"texture_2d", "depth_2d"}) {
            bool isDepth = depth[0] == 'd';
            auto query = [&](const char *what) { return name == std::string("air.get_") + what + "_" + depth; };
            if (query("width") || query("height")) {
                require(op.arg_size() == 2, "Invalid texture size query");
                auto *size = tex(nir_texop_txs, image(isDepth), 0, {{nir_tex_src_lod, arg(1)}});
                return nir_channel(&b, size, query("height"));
            }
            if (query("num_mip_levels")) {
                require(op.arg_size() == 1, "Invalid texture level query");
                return tex(nir_texop_query_levels, image(isDepth), 0, {});
            }
        }
        return nullptr;
    }
    void address(llvm::GetElementPtrInst &op) {
        auto p = pointers.at(op.getPointerOperand());
        llvm::MapVector<llvm::Value *, llvm::APInt> scales;
        llvm::APInt offset(64, 0);
        require(op.collectOffset(module.getDataLayout(), 64, scales, offset), "Unsupported AIR address");
        p.offset = nir_iadd_imm(&b, p.offset, offset.getSExtValue());
        for (auto &[index, stride] : scales)
            p.offset = nir_iadd(&b, p.offset, nir_imul_imm(&b, get(index), stride.getSExtValue()));
        pointers[&op] = p;
    }
    nir_def *call(llvm::CallInst &op) {
        auto *fn = op.getCalledFunction();
        require(fn, "Indirect AIR calls are unsupported");
        auto name = fn->getName().str();
        auto arg = [&](unsigned i) {
            require(i < op.arg_size(), "Missing intrinsic argument");
            return get(op.getArgOperand(i));
        };
        // Keep NIR lanes at 32 bits and round through binary16 at explicit
        // conversion boundaries. The sampler returns 32-bit float lanes.
        if (name.starts_with("air.convert.")) return convert(name, arg(0));
        if (name.starts_with("air.dot.")) return nir_fdot(&b, arg(0), arg(1));
        if (name.starts_with("air.fast_saturate.")) return nir_fsat(&b, arg(0));
        if (name.starts_with("air.mix.")) return nir_flrp(&b, arg(0), arg(1), arg(2));
        // Only reads take it, and they ignore it.
        if (name == "air.get_read_sampler") return nir_imm_int(&b, 0);
        if (auto *v = texturing(op, name)) return v;
        throw std::runtime_error("Unsupported AIR intrinsic " + name);
    }
    // air.convert.<to>.<type>.<from>.<type>, each kind f, s or u. Integer
    // lanes are 32-bit, so only float conversions change a value's bits.
    nir_def *convert(const std::string &name, nir_def *v) {
        auto field = [&](unsigned n) {
            size_t at = 0;
            for (unsigned i = 0; i < n; i++) at = name.find('.', at) + 1;
            return name.substr(at, name.find('.', at) - at);
        };
        auto to = field(2), from = field(4), toType = field(3), fromType = field(5);
        auto lane = [](const std::string &t) { return t.ends_with("i32") || t.ends_with("f32") || t.ends_with("f16"); };
        require(lane(toType) && lane(fromType), "Unsupported AIR conversion");
        if (to == "f" && from == "f")
            return toType.ends_with("f16") ? nir_f2f32(&b, nir_f2f16(&b, v)) : v;
        if (to == "f") return from == "s" ? nir_i2f32(&b, v) : nir_u2f32(&b, v);
        if (from == "f") return to == "s" ? nir_f2i32(&b, v) : nir_f2u32(&b, v);
        return v;
    }
    void store(unsigned i, nir_def *v) {
        auto *md = outputs.at(i);
        auto kind = text(md, 0);
        int slot;
        if (vertex && kind == "air.position") slot = VARYING_SLOT_POS;
        else if (vertex && kind == "air.vertex_output") {
            slot = VARYING_SLOT_VAR0 + link.varying.size();
            link.varying.push_back(text(md, 1));
        } else if (!vertex && kind == "air.render_target" && number(md, 1) == 0)
            slot = FRAG_RESULT_DATA0;
        else throw std::runtime_error("Unsupported AIR output");
        auto *var = nir_variable_create(b.shader, nir_var_shader_out,
            glsl_vector_type(GLSL_TYPE_FLOAT, v->num_components), "output");
        var->data.location = slot;
        var->data.driver_location = b.shader->num_outputs++;
        nir_store_var(&b, var, v, (1u << v->num_components) - 1);
    }
    void instruction(llvm::Instruction &op) {
        auto src = [&](unsigned n) { return get(op.getOperand(n)); };
        nir_def *value = nullptr;
        switch (op.getOpcode()) {
        case llvm::Instruction::GetElementPtr: address(llvm::cast<llvm::GetElementPtrInst>(op)); return;
        case llvm::Instruction::Load: {
            auto p = pointers.at(op.getOperand(0));
            require(op.getType()->getScalarType()->isFloatTy(), "Expected a float buffer element");
            // The translator only reads buffers, so a constant buffer serves
            // where the stage has no shader buffers. Slot 0 stays the default
            // uniform block.
            if (constants) {
                _nir_load_ubo_indices range{};
                range.range = ~0u;
                value = _nir_build_load_ubo(&b, width(op.getType()), 32, nir_imm_int(&b, p.index + 1),
                                            p.offset, range);
                b.shader->info.num_ubos = std::max<unsigned>(b.shader->info.num_ubos, p.index + 2);
            } else {
                value = nir_load_ssbo(&b, width(op.getType()), 32, nir_imm_int(&b, p.index), p.offset);
                b.shader->info.num_ssbos = std::max<unsigned>(b.shader->info.num_ssbos, p.index + 1);
            }
            break;
        }
        case llvm::Instruction::ZExt: value = src(0); break;
        case llvm::Instruction::FAdd: value = nir_fadd(&b, src(0), src(1)); break;
        case llvm::Instruction::FMul: value = nir_fmul(&b, src(0), src(1)); break;
        case llvm::Instruction::Call: value = call(llvm::cast<llvm::CallInst>(op)); break;
        case llvm::Instruction::ExtractValue:
            require(llvm::cast<llvm::ExtractValueInst>(op).getIndices()[0] == 0, "Unsupported sample result");
            value = src(0); break;
        case llvm::Instruction::InsertElement: {
            auto *index = llvm::dyn_cast<llvm::ConstantInt>(op.getOperand(2));
            require(index && index->getZExtValue() < width(op.getType()), "Invalid vector index");
            value = nir_vector_insert_imm(&b, src(0), src(1), index->getZExtValue());
            break;
        }
        case llvm::Instruction::ShuffleVector: {
            auto mask = llvm::cast<llvm::ShuffleVectorInst>(op).getShuffleMask();
            unsigned count = width(op.getType());
            auto *a = src(0), *other = src(1);
            nir_def *lanes[4];
            for (unsigned i = 0; i < count; i++) {
                int j = mask[i];
                lanes[i] = j < 0 ? nir_imm_float(&b, 0) : unsigned(j) < a->num_components
                    ? nir_channel(&b, a, j) : nir_channel(&b, other, j - a->num_components);
            }
            value = nir_vec(&b, lanes, count);
            break;
        }
        case llvm::Instruction::InsertValue: return;
        case llvm::Instruction::Ret: {
            require(op.getNumOperands() == 1, "Missing shader result");
            auto *result = op.getOperand(0);
            if (!result->getType()->isStructTy()) { store(0, get(result)); return; }
            std::vector<nir_def *> parts(outputs.size());
            while (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(result)) {
                auto &part = parts.at(insert->getIndices()[0]);
                if (!part) part = get(insert->getInsertedValueOperand());
                result = insert->getAggregateOperand();
            }
            for (unsigned i = 0; i < parts.size(); ++i) if (parts[i]) store(i, parts[i]);
            return;
        }
        default: throw std::runtime_error(std::string("Unsupported AIR opcode ") + op.getOpcodeName());
        }
        values[&op] = value;
    }
public:
    Lower(llvm::Module &m, Link &l, bool isVertex) : module(m), link(l), vertex(isVertex) {}
    nir_shader *run(pipe_screen *gpu) {
        screen = gpu;
        auto kind = vertex ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
        auto *node = metadata(module, vertex);
        auto *fn = entry(node);
        b = nir_builder_init_simple_shader(kind, screen->nir_options[kind], "%s", fn->getName().str().c_str());
        stage = vertex ? &link.vertex : &link.fragment;
        *stage = {};
        auto &caps = screen->shader_caps[kind];
        constants = !caps.max_shader_buffers;
#ifdef TKP_TEST_SOFTPIPE
        // Lets the software test library draw through the constant buffer path.
        if (getenv("TKP_TEST_CONSTANT_BUFFERS")) constants = true;
#endif
        maxConstantBuffers = caps.max_const_buffers;
        stage->constants = constants;
        try {
            auto *out = llvm::dyn_cast<llvm::MDNode>(field(node, 1));
            require(out && out->getNumOperands() <= 16, "Invalid AIR outputs");
            for (unsigned i = 0; i < out->getNumOperands(); i++)
                outputs.push_back(llvm::dyn_cast<llvm::MDNode>(field(out, i)));
            arguments(*fn, llvm::dyn_cast<llvm::MDNode>(field(node, 2)));
            for (auto &op : fn->front()) instruction(op);
            b.shader->info.num_textures = uint8_t(stage->textures.size());
            nir_shader_gather_info(b.shader, b.impl);
            nir_validate_shader(b.shader, "AIR lowering");
            if (screen->finalize_nir) screen->finalize_nir(screen, b.shader, true);
            return b.shader;
        } catch (...) { ralloc_free(b.shader); throw; }
    }
};
}

Library readLibrary(const void *data, size_t length) {
    auto *p = static_cast<const uint8_t *>(data);
    require(data && length >= 88 && memcmp(data, "MTLB", 4) == 0, "Invalid metallib");
    auto first = read<uint64_t>(p, length, 72), size = read<uint64_t>(p, length, 80);
    require(first <= length && size <= length - first, "Invalid AIR section");
    Library library;
    for (size_t pos = first; pos < first + size;) {
        size_t remain = first + size - pos;
        auto *record = p + pos;
        require(read<uint32_t>(record, remain, 0) == 0x0b17c0de, "Missing AIR wrapper");
        auto offset = read<uint32_t>(record, remain, 8), n = read<uint32_t>(record, remain, 12);
        require(offset >= 20 && offset <= remain && n && n <= remain - offset, "Invalid AIR size");
        Function fn{"", {record + offset, record + offset + n}, false};
        llvm::LLVMContext context;
        auto m = parse(fn, context);
        fn.vertex = metadata(*m, true) != nullptr;
        auto *node = metadata(*m, fn.vertex);
        if (node) {
            auto *ref = llvm::dyn_cast<llvm::ValueAsMetadata>(field(node, 0));
            require(ref && llvm::isa<llvm::Function>(ref->getValue()), "Invalid entry point");
            fn.name = ref->getValue()->getName().str();
            library.push_back(std::move(fn));
        }
        pos += (size_t(offset) + n + 15) & ~size_t(15);
    }
    require(!library.empty(), "No graphics functions in metallib");
    return library;
}
nir_shader *translate(pipe_screen *screen, const Function &fn, Link &link) {
    llvm::LLVMContext context;
    auto module = parse(fn, context);
    return Lower(*module, link, fn.vertex).run(screen);
}
}
