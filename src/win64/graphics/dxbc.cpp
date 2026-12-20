#include "win64/graphics/dxbc.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>

namespace transmute::win64::dxbc {
namespace {

using Dword = std::uint32_t;
using Bytes = std::span<const std::byte>;
using Mask = std::bitset<8>;
struct Invalid {};
void check(bool valid) { if (!valid) throw Invalid{}; }

Dword field(Bytes bytes, std::size_t offset) {
    check(offset <= bytes.size() && bytes.size() - offset >= sizeof(Dword));
    Dword word;
    std::memcpy(&word, bytes.data() + offset, sizeof(word));
    return word;
}

struct Parts { Bytes input, output, shader; };

Parts split(Bytes bytes) {
    // Public DXContainer header and part layout. Our first supported form
    // uses owned unsigned bytecode. There is no proprietary validator here.
    check(bytes.size() >= 32 && bytes.size() <= (1u << 20) && field(bytes, 0) == 0x43425844);
    for (unsigned i = 4; i < 20; i += 4) check(!field(bytes, i));
    check(field(bytes, 20) == 1 && field(bytes, 24) == bytes.size());
    const auto count = field(bytes, 28);
    check(count == 3);
    Parts result{};
    std::size_t end = 32 + 4 * count;
    for (unsigned i = 0; i < count; ++i) {
        const std::size_t start = field(bytes, 32 + i * 4);
        check(start >= end && !(start & 3));
        const auto kind = field(bytes, start), length = field(bytes, start + 4);
        end = start + 8 + length;
        check(end <= bytes.size());
        const auto payload = bytes.subspan(start + 8, length);
        if (kind == 0x4e475349) result.input = payload;       // ISGN
        else if (kind == 0x4e47534f) result.output = payload; // OSGN
        else if (kind == 0x52444853) result.shader = payload; // SHDR
        else throw Invalid{};
    }
    check(end == bytes.size() && !result.input.empty() && !result.output.empty() && !result.shader.empty());
    return result;
}

std::vector<Semantic> signature(Bytes data, bool input) {
    const auto count = field(data, 0);
    check(count <= 8 && field(data, 4) == 8);
    std::vector<Semantic> entries;
    Mask registers;
    for (unsigned i = 0; i < count; ++i) {
        const auto at = 8 + i * 24;
        auto name = field(data, at);
        check(name >= 8 + count * 24 && name < data.size());
        Semantic entry;
        while (name < data.size() && data[name] != std::byte{}) {
            auto c = static_cast<char>(data[name++]);
            if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
            check(entry.name.size() < 64 && ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'));
            entry.name.push_back(c);
        }
        check(!entry.name.empty() && name < data.size());
        entry.index = field(data, at + 4);
        entry.system = field(data, at + 8);
        entry.reg = field(data, at + 16);
        check(entry.reg < registers.size() && !registers[entry.reg]);
        const auto mask = field(data, at + 20);
        entry.mask = mask & 15;
        check(field(data, at + 12) == 3 && entry.mask && !(mask & 0xfffff0f0u));
        // ISGN records the always-read lanes. OSGN records the lanes
        // never written. This straight-line subset writes its entire output.
        const auto usage = mask >> 8;
        check(input ? !(usage & ~entry.mask) : !(usage & entry.mask));
        registers.set(entry.reg);
        entries.push_back(std::move(entry));
    }
    return entries;
}

struct Words {
    Bytes data;
    Dword read() {
        auto word = field(data, 0);
        data = data.subspan(4);
        return word;
    }
};

// All emitted names come from checked register numbers. No source text,
// symbol name or other arbitrary guest string is spliced into Metal source.
struct Lowering {
    Program program;
    Mask inputs, outputs, declared_in, declared_out, resources, samplers;
    std::array<unsigned, 8> constant_sizes{}, input_mask{}, output_mask{}, assigned{};
    std::array<unsigned, 64> written{};
    unsigned temporaries{};
    std::string body;
    bool vertex{}, global_flags{};

    void interface() {
        std::string in, out;
        bool position = false;
        for (const auto& sig : program.inputs) {
            check(!sig.system);
            inputs.set(sig.reg);
            input_mask[sig.reg] = sig.mask;
            const auto id = std::to_string(sig.reg);
            in += "float4 v" + id + (vertex ? " [[attribute(" : " [[user(locn") + id + ")]];\n";
        }
        for (const auto& sig : program.outputs) {
            outputs.set(sig.reg);
            output_mask[sig.reg] = sig.mask;
            const auto id = std::to_string(sig.reg);
            if (!vertex) {
                check(!sig.reg && !sig.index && sig.name == "SV_TARGET" && (!sig.system || sig.system == 64));
            } else if (sig.system == 1) {
                check(!position && !sig.index && sig.mask == 15 && sig.name == "SV_POSITION");
                position = true;
                out += "float4 v" + id + " [[position]];\n";
            } else {
                check(!sig.system);
                out += "float4 v" + id + " [[user(locn" + id + ")]];\n";
            }
        }
        check(vertex ? position : outputs.count() == 1);
        // Floating-point arithmetic flushes subnormal operands and results.
        // Bitwise moves must preserve their payloads. min/max must return the
        // non-NaN operand, including for saturation of a NaN to zero.
        program.msl = R"(#include <metal_stdlib>
using namespace metal;
inline float4 tm_ftz(float4 x) {
    uint4 bits = as_type<uint4>(x);
    return as_type<float4>(select(bits, bits & 0x80000000u, (bits & 0x7f800000u) == 0u));
}
inline float4 tm_min(float4 a, float4 b) {
    return select(select(fmin(a,b), a, isnan(b)), b, isnan(a));
}
inline float4 tm_max(float4 a, float4 b) {
    return select(select(fmax(a,b), a, isnan(b)), b, isnan(a));
}
inline float4 tm_sat(float4 x) {
    return tm_min(tm_max(tm_ftz(x),float4(0.0f)),float4(1.0f));
}
)";

        if (!in.empty()) program.msl += "struct Inputs {\n" + in + "};\n";
        if (vertex) program.msl += "struct Outputs {\n" + out + "};\n";
        program.msl += vertex ? "vertex Outputs tm_vertex(" : "fragment float4 tm_pixel(";
        if (!in.empty()) program.msl += "Inputs src [[stage_in]]";
    }

    void parameters() {
        bool comma = inputs.any();
        for (unsigned i = 0; i < 8; ++i) {
            const auto slot = std::to_string(i);
            if (program.constants[i]) {
                if (comma) program.msl += ", ";
                // Stage constants use 1..8. IA streams are remapped above them.
                program.msl += "constant float4* cb" + slot + " [[buffer(" + std::to_string(i+1) + ")]]";
                comma = true;
            }
            if (program.textures & (1u << i)) {
                if (comma) program.msl += ", ";
                program.msl += program.array_textures & (1u << i) ? "texture2d_array" : "texture2d";
                program.msl += "<float> t" + slot + " [[texture(" + slot + ")]]";
                comma = true;
            }
            if (program.samplers & (1u << i)) {
                if (comma) program.msl += ", ";
                program.msl += "sampler s" + slot + " [[sampler(" + slot + ")]]";
                comma = true;
            }
        }
        program.msl += vertex ? ") {\nOutputs dst = {};\n" : ") {\nfloat4 dst = float4(0.0f);\n";
    }

    static unsigned operand(Words& words, Dword shape) {
        check(words.read() == shape);
        const auto index = words.read();
        check(index < 8);
        return index;
    }

    void declaration(unsigned opcode, Dword controls, Words& words) {
        check(body.empty());
        if (opcode == 106) { // dcl_globalFlags, refactoringAllowed
            check(!global_flags && !(controls & ~1u));
            global_flags = true;
            return;
        }
        if (opcode == 104) { // dcl_temps
            check(!controls && !temporaries);
            temporaries = words.read();
            check(temporaries && temporaries <= written.size());
            return;
        }
        if (opcode == 89) { // dcl_constantbuffer cbN[size], immediateIndexed
            const auto buffer = operand(words, 0x208e46);
            const auto size = words.read();
            check(!controls && !constant_sizes[buffer] && size && size <= 4096);
            constant_sizes[buffer] = size;
            return;
        }
        if (opcode == 88 || opcode == 90) {
            check(!vertex);
            if (opcode == 88) { // dcl_resource_texture2d / texture2darray, float4
                auto index = operand(words, 0x107000);
                check((controls == 3 || controls == 8) && !resources[index] && words.read() == 0x5555);
                resources.set(index);
                if (controls == 8) program.array_textures |= 1u << index;
            } else { // dcl_sampler mode_default
                auto index = operand(words, 0x106000);
                check(!controls && !samplers[index]);
                samplers.set(index);
            }
            return;
        }
        const bool input = opcode == 95 || opcode == 98;
        const auto token = words.read(), index = words.read();
        check((token & ~0xf0u) == (input ? 0x101002u : 0x102002u) && index < 8);
        const auto mask = (token >> 4) & 15;
        if (input) {
            // dcl_input or dcl_input_ps linear.
            check(vertex ? opcode == 95 && !controls : opcode == 98 && controls == 2);
            check(inputs[index] && !declared_in[index] && mask == input_mask[index]);
            declared_in.set(index);
        } else {
            check(!controls && outputs[index] && !declared_out[index] && mask == output_mask[index]);
            auto it = std::ranges::find(program.outputs, index, &Semantic::reg);
            if (opcode == 103) check(vertex && it->system == 1 && words.read() == 1);
            else check(opcode == 101 && (!vertex || !it->system));
            declared_out.set(index);
        }
    }

    static std::string swizzle(Dword token) {
        std::string result = ".";
        for (unsigned component = 0; component < 4; ++component)
            result += "xyzw"[(token >> (4 + 2 * component)) & 3];
        return result;
    }

    // The consumer determines which post-swizzle components are needed.
    // For example, dp3 r0.x consumes xyz, while mov r0.x consumes only x.
    struct Source {
        std::string value;
        unsigned available{15};

        std::string read(unsigned lanes) const {
            check(!(lanes & ~available));
            return value;
        }
    };

    Source source(Words& words, bool scalar = false) {
        auto token = words.read();
        unsigned modifier = 0;
        if (token & 0x80000000u) {
            token &= 0x7fffffffu;
            const auto extension = words.read();
            check((extension & ~0xc0u) == 1); // NEG, ABS, ABSNEG, no further extensions
            modifier = extension >> 6;
        }
        Source result;
        auto& expr = result.value;
        if (token == 0x4001) {
            expr = "as_type<float>(" + std::to_string(words.read()) + "u)";
            if (!scalar) expr = "float4(" + expr + ")";
        } else if (token == 0x4002) {
            check(!scalar);
            expr = "as_type<float4>(uint4(";
            for (unsigned i = 0; i < 4; ++i) {
                if (i) expr += ",";
                expr += std::to_string(words.read()) + "u";
            }
            expr += "))";
        } else {
            const bool select = (token & 0xfcfu) == 0xau;
            check(select || (!scalar && (token & 15) == 6));
            const auto shape = token & ~0xfffu;
            const auto index = words.read();
            unsigned valid = 15;
            if (shape == 0x208000) {
                const auto vector = words.read();
                check(index < constant_sizes.size() && vector < constant_sizes[index]);
                auto& count = program.constants[index];
                count = std::max(count, std::uint16_t(vector+1));
                expr = "cb" + std::to_string(index) + "[" + std::to_string(vector) + "]";
            } else if (shape == 0x100000) {
                check(index < temporaries);
                valid = written[index];
                expr = "r" + std::to_string(index);
            } else {
                check(shape == 0x101000 && index < 8 && declared_in[index]);
                valid = input_mask[index];
                expr = "src.v" + std::to_string(index);
            }
            if (select) {
                const unsigned lane = (token >> 4) & 3;
                check(valid & (1u << lane));
                expr += std::string(".") + "xyzw"[lane];
                if (!scalar) expr = "float4(" + expr + ")";
            } else {
                expr += swizzle(token);
                for (unsigned lane = 0; lane < 4; ++lane)
                    if (!(valid & (1u << ((token >> (4 + 2 * lane)) & 3))))
                        result.available &= ~(1u << lane);
            }
        }
        if (modifier & 2) expr = "fabs(" + expr + ")";
        if (modifier & 1) expr = "(-" + expr + ")";
        return result;
    }

    std::string sample(Words& words, bool explicit_lod) {
        check(!vertex);
        const auto coordinates = source(words);
        const auto shape = words.read(), texture = words.read();
        check((shape & ~0xff0u) == 0x107006 && texture < 8 && resources[texture]);
        const auto sampler = operand(words, 0x106000);
        check(samplers[sampler]);
        program.textures |= 1u << texture;
        program.samplers |= 1u << sampler;
        const auto view = "t" + std::to_string(texture);
        const bool array = program.array_textures & (1u << texture);
        const auto xy = coordinates.read(array ? 7 : 3);
        auto arguments = "s" + std::to_string(sampler) + ", (" + xy + ").xy";
        if (array) {
            // Array coordinates round to nearest even and clamp within the view.
            arguments += ", uint(clamp(rint((" + xy + ").z),0.0f,float(" +
                         view + ".get_array_size()-1u)))";
        }
        if (explicit_lod) arguments += ", level(" + source(words,true).value + ")";
        return view + ".sample(" + arguments + ")" + swizzle(shape);
    }

    std::string arithmetic(Dword opcode, Words& words, unsigned mask) {
        if (opcode == 54) return source(words).read(mask); // mov
        if (opcode == 69 || opcode == 72) return sample(words, opcode == 72);
        const bool dot = opcode >= 15 && opcode <= 17;
        const auto lanes = dot ? (1u << (opcode - 13)) - 1 : mask;
        auto next = [&] { return "tm_ftz(" + source(words).read(lanes) + ")"; };
        const auto a = next();
        const auto b = next();
        std::string expr;
        switch (opcode) {
        case 0: expr = a + " + " + b; break; // add
        case 15: case 16: case 17: { // dp2, dp3, dp4
            const auto suffix = std::string(".xyzw", opcode - 12);
            expr = "float4(dot(" + a + suffix + "," + b + suffix + "))";
            break;
        }
        case 50: expr = "fma(" + a + "," + b + "," + next() + ")"; break; // mad
        case 51: expr = "tm_min(" + a + "," + b + ")"; break;
        case 52: expr = "tm_max(" + a + "," + b + ")"; break;
        case 56: expr = a + " * " + b; break; // mul
        default: throw Invalid{};
        }
        return "tm_ftz(" + expr + ")";
    }

    void instruction(Dword opcode, Dword controls, Words& words) {
        if ((opcode >= 88 && opcode <= 90) || opcode == 95 || opcode == 98 ||
            opcode == 101 || opcode == 103 || opcode == 104 || opcode == 106)
            return declaration(opcode, controls, words);
        check(!(controls & ~4u) && inputs == declared_in && outputs == declared_out);
        const auto dest = words.read(), index = words.read();
        const bool temp = (dest & ~0xf0u) == 0x100002;
        const auto mask = (dest >> 4) & 15;
        check(mask);
        if (temp) check(index < temporaries);
        else check((dest & ~0xf0u) == 0x102002 && index < 8 && !(mask & ~output_mask[index]));

        auto expression = arithmetic(opcode, words, mask);
        if (controls & 4) expression = "tm_sat(" + expression + ")";
        std::string target;
        if (temp) {
            target = "r" + std::to_string(index);
            if (!written[index]) body += "float4 " + target + " = float4(0.0f);\n";
            written[index] |= mask;
        } else {
            target = vertex ? "dst.v" + std::to_string(index) : std::string("dst");
            assigned[index] |= mask;
        }
        std::string suffix;
        if (mask != 15) {
            suffix = ".";
            for (unsigned i = 0; i < 4; ++i)
                if (mask & (1u << i)) suffix += "xyzw"[i];
        }
        body += target + suffix + " = (" + expression + ")" + suffix + ";\n";
    }

    Program run(Parts parts, Stage stage) {
        program = {stage, signature(parts.input, true), signature(parts.output, false), {}};
        vertex = stage == Stage::Vertex;
        interface();
        Words shader{parts.shader};
        check(shader.read() == (vertex ? 0x10040u : 0x40u));
        check(shader.read() * 4ull == parts.shader.size() && parts.shader.size() <= 65536);
        for (unsigned count = 0; count < 256; ++count) {
            const auto op = shader.read();
            const auto length = (op >> 24) & 127;
            check(length && !(op >> 31) && 4 * (length - 1) <= shader.data.size());
            if (op == 0x0100003e) { // ret
                check(shader.data.empty() && assigned == output_mask && outputs.any());
                parameters();
                program.msl += body + "return dst;\n}\n";
                return std::move(program);
            }
            Words words{shader.data.first(4 * (length - 1))};
            shader.data = shader.data.subspan(words.data.size());
            instruction(op & 0x7ff, (op >> 11) & 0x1fff, words);
            check(words.data.empty());
        }
        throw Invalid{};
    }
};

} // namespace

std::optional<Program> translate(Bytes data, Stage stage) {
    try {
        return Lowering{}.run(split(data), stage);
    } catch (const Invalid&) {
        return std::nullopt;
    }
}

} // namespace transmute::win64::dxbc
