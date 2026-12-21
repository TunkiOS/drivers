#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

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
struct Link {
    std::vector<std::string> varying;
    uint32_t vertexBuffers = 0;
    uint32_t fragmentBuffers = 0;
    // Set for a stage whose GPU has no shader buffers there, such as any
    // a3xx stage. Its buffers are read as constant buffer index + 1.
    bool vertexConstants = false;
    bool fragmentConstants = false;
    uint32_t textureMask = 0;
    uint32_t mipMask = 0;
};
nir_shader *translate(pipe_screen *screen, const Function &function, Link &link);
}
