#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "TKPMetal.h"

struct pipe_screen;
struct nir_shader;
namespace Gallium {
struct Function {
    std::string name;
    std::vector<uint8_t> bitcode;
    bool vertex;
};
using Library = std::vector<Function>;
Library readLibrary(const void *data, size_t length);
// A sampler one Gallium sampler slot holds: the sampler state bound at a Metal
// index, or a constant sampler from the function, in Metal descriptor values.
struct Sampler {
    int index = -1;
    TKPMetal_sampler_descriptor state{};
    // Read through sample_compare, so the slot carries the comparison.
    bool compare = false;
};
struct Stage {
    uint32_t buffers = 0;
    // Set for a stage whose GPU has no shader buffers there, such as any
    // a3xx stage. Its buffers are read as constant buffer index + 1.
    bool constants = false;
    // Gallium slot i reads Metal texture textures[i] through samplers[j].
    std::vector<unsigned> textures;
    std::vector<Sampler> samplers;
};
struct Link {
    std::vector<std::string> varying;
    Stage vertex, fragment;
};
nir_shader *translate(pipe_screen *screen, const Function &function, Link &link);
}
