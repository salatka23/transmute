#include "win64/abi/call.hpp"
#include "win64/graphics/graphics.hpp"
#include "win64/graphics/dxbc.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace transmute::win64;

namespace {

using Dword = std::uint32_t;
constexpr Va device_out = 0x10000, context_out = 0x10010, level_out = 0x10020, object_out = 0x10030;
constexpr Va desc = 0x11000, data = 0x12000, initial = 0x13000, mapped = 0x14000;
constexpr Va invalid = 0x80070057, bad_pointer = 0x80004003;

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

struct Harness {
    Memory memory;
    VirtualMemory vm{memory};
    Graphics gfx{memory,vm};
    std::map<Va,std::string> symbols;
    Harness() {
        memory.map(0x10000, 0x6000, Read | Write);
        gfx.bind([&](std::string_view, std::string_view name) {
            const auto token = service_base + 16 * symbols.size();
            symbols.emplace(token, name);
            return token;
        });
    }
    Va service(std::string_view name, std::initializer_list<Va> args) {
        Call c(memory, {args.begin(),args.size()});
        return gfx.dispatch(name,c).value();
    }
    Va method(Va p, unsigned slot, std::initializer_list<Va> args = {}) {
        std::vector<Va> values{p};
        values.insert(values.end(),args);
        auto token = memory.read<Va>(memory.read<Va>(p) + 8 * slot);
        Call c(memory, values);
        auto result = gfx.dispatch(symbols.at(token), c);
        check(bool(result), "unregistered COM method");
        return *result;
    }
};

void shader_checks() {
    // Independent one-output SM4 pixel shader with no inputs. Fixed byte
    // offsets allow one-field regressions for each container boundary.
    const std::array<Dword,44> valid{
        0x43425844,0,0,0,0,1,176,3,44,60,112,
        0x4e475349,8,0,8,
        0x4e47534f,44,1,8,32,0,64,3,0,15,0x545f5653,0x65677261,0x74,
        0x52444853,56,0x40,14,0x03000065,0x1020f2,0,
        0x08000036,0x1020f2,0,0x4002,0x3f800000,0,0,0x3f800000,0x0100003e
    };
    const auto input = std::as_bytes(std::span(valid));
    using enum dxbc::Stage;
    auto parsed = dxbc::translate(input, Pixel);
    check(parsed && parsed->inputs.empty() && parsed->outputs.size() == 1 &&
          parsed->outputs.front().name == "SV_TARGET", "fixed pixel shader");
    check(!dxbc::translate(input, Vertex), "pixel program accepted as vertex program");
    for (unsigned length = 0; length < input.size(); ++length)
        check(!dxbc::translate(input.first(length), Pixel), "truncated DXBC accepted");
    constexpr std::pair<unsigned,Dword> invalid_fields[]{
        {6, UINT32_MAX}, {8, 0}, {9, 44}, {10, UINT32_MAX}, {16, UINT32_MAX}, {19, 44},
        {23, 8}, {24, 0x1000f}, {31, 15}, {32, 0x03001065}, {33, 0x1020e2},
        {35, 0x080007ff}, {35, 0x07000036}, {37, UINT32_MAX}, {38, 0x4001}, {43, 0}
    };
    for (auto [index, word] : invalid_fields) {
        auto changed = valid;
        changed[index] = word;
        check(!dxbc::translate(std::as_bytes(std::span(changed)), Pixel), "invalid shader field accepted");
    }
}

void test(Harness& h) {
    auto& m = h.memory;
    constexpr auto factory = "D3D11CreateDevice";
    check(Graphics::supports(factory) && !Graphics::supports("D3D11.Map"), "private method advertised");
    check(h.service(factory,{0,5,0,0,0,0,7,device_out,level_out,context_out}) == 0x887a0004,
          "unsupported software driver accepted");
    check(h.service(factory,{0,1,0,0,0,0,7,0,level_out,0}) == 0 && m.read<Dword>(level_out) == 0xb000 &&
          h.gfx.statistics().live_objects == 0, "feature-level query allocated a device");
    check(!h.service(factory,{0,1,0,0,0,0,7,device_out,0,0}), "device without context");
    const auto device = m.read<Va>(device_out);
    h.method(device,40,{context_out});
    const auto context = m.read<Va>(context_out);
    check(device && context && h.gfx.statistics().live_objects == 2, "lazy context creation");
    check(h.method(device,5,{0x15fff,0,object_out}) == bad_pointer && !m.read<Va>(object_out),
          "unmapped descriptor accepted");
    m.write(desc,std::array<Dword,11>{3,2,1,1,28,1,0,0,0x20,0,0});
    m.write(initial,data);
    m.write(initial+8,8u);
    check(h.method(device,5,{desc,initial,object_out}) == invalid, "undersized initial pitch accepted");
    constexpr std::array<Dword,8> pixels{0x01020304,2,3,0xdeadbeef,4,5,0xfedcba98,0xbaadf00d};
    m.write(data,pixels);
    m.write(initial+8,16u);
    check(!h.method(device,5,{desc,initial,object_out}), "initial-data upload");
    const auto source = m.read<Va>(object_out);
    m.write(desc,std::array<Dword,11>{3,2,1,1,28,1,0,3,0,0x30000,0});
    check(!h.method(device,5,{desc,0,object_out}), "staging texture");
    const auto stage = m.read<Va>(object_out);
    m.write(desc,std::array<Dword,5>{28,4,0,0,0});
    check(!h.method(device,9,{source,desc,object_out}), "explicit view descriptor");
    const auto view = m.read<Va>(object_out);
    check(h.method(source,2) == 1, "view did not retain texture");
    h.method(view,7,{object_out});
    check(m.read<Va>(object_out) == source && !h.method(view,2), "GetResource identity or view lifetime");
    h.method(context,47,{stage,source});
    check(!h.method(source,2), "source leaked");
    check(h.method(context,14,{stage,0,1,0,0x15fff}) == bad_pointer, "unmapped mapping output");
    check(!h.method(context,14,{stage,0,3,0,mapped}), "read-write map after failure");
    const auto ptr = m.read<Va>(mapped);
    const auto pitch = m.read<Dword>(mapped+8);
    check(pitch >= 12 && m.read<Dword>(ptr) == pixels[0] && m.read<Dword>(ptr+pitch+8) == pixels[6],
          "row pitch or upload mismatch");
    check(h.method(context,14,{stage,0,1,0,mapped}) == 0x887a0001, "double map accepted");
    m.write(ptr + pitch, 0x1badc0deu);
    h.method(context,15,{stage,0});
    check(!h.method(context,14,{stage,0,1,0,mapped}) &&
          m.read<Dword>(m.read<Va>(mapped)+m.read<Dword>(mapped+8)) == 0x1badc0de,
          "Unmap did not upload a written texel");
    h.method(context,15,{stage,0});
    check(h.method(device,2) == 2 && !h.method(stage,2) && !h.method(context,2), "child lifetime");
    const auto stats = h.gfx.statistics();
    check(stats.metal_commands == 1 && stats.live_objects == 0, "Metal count or object leak");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    shader_checks();
    Harness h;
    test(h);
    std::printf("graphics_tests_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"graphics: %s\n",e.what());
    return 1;
}
