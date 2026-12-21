#pragma once

#include "win64/memory.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// OpenGL 3.2-4.1 core profile on the host's CGL core context. Entry points
// are generated from the Khronos registry (tools/gl/gen_gl_core.py); a few
// that hold host state are handwritten. Guest pointers are checked guest
// VAs; with flat guest memory an accessible range is passed to the host
// directly, otherwise the bytes are copied through Memory.
namespace glcore {

struct Shared;

// The guest's default framebuffer is a private FBO in each context. Guest
// framebuffer name 0 always refers to it.
struct State {
    std::shared_ptr<Shared> shared;
    unsigned framebuffer{}, color{}, depth{};
    unsigned width{}, height{};
    unsigned draw_binding{}, read_binding{}; // guest-visible names
    unsigned error{};                        // pending guest-visible GL error
    int interval{1};                         // wglSwapIntervalEXT
    double next_present{};                   // steady-clock seconds
    std::map<unsigned,Va> extension_strings;

    explicit State(State* share);
    State(const State&) = delete;
    State& operator=(const State&) = delete;
};

// Services the Win64 OpenGL front end provides to the core path.
struct Host {
    VirtualMemory& vm;
    std::function<Va(Call&,std::string_view)> string; // cached guest C string
};

bool known(std::string_view name);
bool exported(std::string_view name); // OpenGL 1.0/1.1 export of opengl32.dll
void names(const std::function<void(std::string_view)>& visit);

// The context must be current on the calling host thread.
void create_default(State& state, unsigned width, unsigned height);
void resize(State& state, unsigned width, unsigned height);
void release(State& state, Host& host);
// Read the default color buffer as top-down RGBA8 rows.
std::vector<std::byte> read_default(State& state);
Va call(std::string_view name, Call& call, State& state, Host& host);

} // namespace glcore
} // namespace transmute::win64
