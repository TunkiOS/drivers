// Translate a read-only, straight-line AIR graphics entry point into Gallium NIR.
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
#include <unordered_map>
#include "pipe/p_screen.h"
#include "compiler/nir/nir_builder.h"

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

class Lower {
    nir_builder b;
    llvm::Module &module;
    Link &link;
    bool vertex;
    bool constants = false;
    unsigned maxConstantBuffers = 0;
    std::unordered_map<llvm::Value *, nir_def *> values;
    std::unordered_map<llvm::Value *, unsigned> resources;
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
                (vertex ? link.vertexBuffers : link.fragmentBuffers) |= 1u << i;
            } else if (kind == "air.texture" && !vertex) resources[&arg] = location(md);
            else throw std::runtime_error("Unsupported AIR argument " + kind);
        }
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
        if (name.starts_with("air.convert.f.") && name.find("f16.f.") != std::string::npos)
            return nir_f2f32(&b, nir_f2f16(&b, arg(0)));
        if (name.starts_with("air.convert.f.")) return arg(0);
        if (name.starts_with("air.dot.")) return nir_fdot(&b, arg(0), arg(1));
        if (name.starts_with("air.fast_saturate.")) return nir_fsat(&b, arg(0));
        if (name.starts_with("air.mix.")) return nir_flrp(&b, arg(0), arg(1), arg(2));
        if (name.starts_with("air.sample_texture_2d.")) {
            require(op.arg_size() >= 3 && !vertex, "Invalid sample operation");
            unsigned i = resources.at(op.getArgOperand(0));
            auto *state = llvm::dyn_cast<llvm::GlobalVariable>(op.getArgOperand(1)->stripPointerCasts());
            require(state && state->hasInitializer(), "Expected a constant sampler");
            auto *word = llvm::dyn_cast_or_null<llvm::ConstantInt>(state->getInitializer()->getAggregateElement(0u));
            require(word && word->getBitWidth() == 64, "Invalid sampler state");
            uint64_t bits = word->getZExtValue();
            require((bits & ~0x4000ull) == 34901797601020489ull, "Expected a normalized linear clamp sampler");
            if (bits & 0x4000) link.mipMask |= 1u << i;
            link.textureMask |= 1u << i;
            nir_tex_builder tex{};
            tex.coord = arg(2);
            tex.texture_index = tex.sampler_index = i;
            tex.dim = GLSL_SAMPLER_DIM_2D;
            tex.dest_type = nir_type_float32;
            auto *sample = nir_build_tex_struct(&b, nir_texop_tex, tex);
            if (name.ends_with("f16")) return nir_f2f32(&b, nir_f2f16(&b, sample));
            return sample;
        }
        throw std::runtime_error("Unsupported AIR intrinsic " + name);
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
    nir_shader *run(pipe_screen *screen) {
        auto stage = vertex ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
        auto *node = metadata(module, vertex);
        auto *fn = entry(node);
        b = nir_builder_init_simple_shader(stage, screen->nir_options[stage], "%s", fn->getName().str().c_str());
        auto &caps = screen->shader_caps[stage];
        constants = !caps.max_shader_buffers;
#ifdef TKP_TEST_SOFTPIPE
        // Lets the software test library draw through the constant buffer path.
        if (getenv("TKP_TEST_CONSTANT_BUFFERS")) constants = true;
#endif
        maxConstantBuffers = caps.max_const_buffers;
        (vertex ? link.vertexConstants : link.fragmentConstants) = constants;
        try {
            auto *out = llvm::dyn_cast<llvm::MDNode>(field(node, 1));
            require(out && out->getNumOperands() <= 16, "Invalid AIR outputs");
            for (unsigned i = 0; i < out->getNumOperands(); i++)
                outputs.push_back(llvm::dyn_cast<llvm::MDNode>(field(out, i)));
            arguments(*fn, llvm::dyn_cast<llvm::MDNode>(field(node, 2)));
            for (auto &op : fn->front()) instruction(op);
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
