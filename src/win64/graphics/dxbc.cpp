#include "win64/graphics/dxbc.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <cstring>
#include <string_view>

namespace transmute::win64::dxbc {
namespace {

using Dword = std::uint32_t;
using Bytes = std::span<const std::byte>;
using Mask = std::bitset<8>;
constexpr Dword position_id = 1, vertex_id = 6, instance_id = 8;
struct Invalid {};
void check(bool valid) { if (!valid) throw Invalid{}; }

Dword field(Bytes bytes, std::size_t offset) {
    check(offset <= bytes.size() && bytes.size() - offset >= sizeof(Dword));
    Dword word;
    std::memcpy(&word, bytes.data() + offset, sizeof(word));
    return word;
}

struct Parts { Bytes input, output, shader; bool extended{}; };

std::atomic<ContainerVerifier> g_container_verifier{nullptr};

Parts split(Bytes bytes, ContainerVerifier verifier) {
    // Public DXContainer header and part layout. Unsigned (all-zero digest)
    // test containers are accepted directly; non-zero digests require a
    // trusted container verifier (e.g. vkd3d_shader_parse_dxbc with flags == 0).
    check(bytes.size() >= 32 && bytes.size() <= (1u << 20) && field(bytes, 0) == 0x43425844);
    check(field(bytes, 20) == 1 && field(bytes, 24) == bytes.size());
    const bool has_checksum = field(bytes, 4) || field(bytes, 8) || field(bytes, 12) || field(bytes, 16);
    const auto count = field(bytes, 28);
    check(count >= 3 && count <= 16);
    std::array<Dword,16> seen{};
    Parts result{};
    std::size_t end = 32 + 4 * count;
    for (unsigned i = 0; i < count; ++i) {
        const std::size_t start = field(bytes, 32 + i * 4);
        check(start >= end && !(start & 3) && start <= bytes.size() && bytes.size() - start >= 8);
        const auto kind = field(bytes, start), length = field(bytes, start + 4);
        check(length <= bytes.size() - start - 8);
        end = start + 8 + length;
        for (unsigned j = 0; j < i; ++j) check(kind != seen[j]);
        seen[i] = kind;
        const auto payload = bytes.subspan(start + 8, length);
        if (kind == 0x4e475349) result.input = payload;       // ISGN
        else if (kind == 0x4e47534f) result.output = payload; // OSGN
        else if (kind == 0x52444853 || kind == 0x58454853) { // SHDR, SHEX
            check(result.shader.empty() && !payload.empty());
            result.shader = payload;
            result.extended = kind == 0x58454853;
        } else {
            // STAT and RDEF contain optional statistics and reflection.
            // Only the checked executable declarations drive Metal bindings.
            check(kind == 0x54415453 || kind == 0x46454452);
        }
    }
    check(end == bytes.size() && !result.input.empty() && !result.output.empty() && !result.shader.empty());
    if (has_checksum) check(verifier != nullptr && verifier(bytes));
    return result;
}

std::vector<Semantic> signature(Bytes data, bool input) {
    const auto count = field(data, 0);
    check(count <= 8 && field(data, 4) == 8);
    std::vector<Semantic> entries;
    entries.reserve(count);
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
        const bool generated = input && (entry.system == vertex_id || entry.system == instance_id);
        check(field(data, at + 12) == (generated ? 1u : 3u) && entry.mask && !(mask & 0xfffff0f0u));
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
    Mask inputs, outputs, declared_in, declared_out;
    struct Srv {
        unsigned dimension{};
        Component component{};
        BufferType buffer;
        bool declared() const { return dimension || buffer.stride; }
    };
    std::array<Srv,128> resources{};
    std::bitset<16> samplers, comparison_samplers;
    std::array<unsigned,14> constant_sizes{};
    std::bitset<14> dynamic_constants;
    unsigned used_textures{}, used_samplers{}, used_constants{};
    std::array<unsigned, 8> input_mask{}, output_mask{}, assigned{};
    std::array<unsigned, 64> written{};
    // Each path records which lanes are definitely initialized. At a join
    // a lane is available only if both incoming paths initialized it.
    struct Branch {
        std::array<unsigned,64> temporaries;
        std::array<unsigned,8> outputs;
        bool has_else{};
    };
    std::vector<Branch> branches;
    unsigned temporaries{};
    std::string body;
    bool vertex{}, compute{}, global_flags{}, stage_in{}, has_vertex_id{}, has_instance_id{};
    Mask declared_uavs, atomic_uavs;
    bool buffer_access{}, buffer_store{};
    // All g# declarations share a 32 KiB per-group budget. Pack sparse
    // register names into one allocation with independently bounded views.
    struct GroupRange {
        unsigned slot, first, records, stride; // storage in DWORDs
        bool raw;
    };
    std::vector<GroupRange> shared;
    unsigned shared_words{};
    // vThreadID, vThreadGroupID, vThreadIDInGroup, flattened group index.
    std::array<unsigned,4> thread_mask{};
    std::array<unsigned,8> input_system{};

    static Component component_type(Dword type) {
        switch (type) {
        case 0x1111: return Component::Unorm;
        case 0x3333: return Component::Sint;
        case 0x4444: return Component::Uint;
        default: check(type == 0x5555); return Component::Float;
        }
    }

    static std::string scalar(Component type) {
        return type == Component::Uint ? "uint" : type == Component::Sint ? "int" : "float";
    }

    void interface() {
        std::string in, out;
        bool position = false;
        for (const auto& sig : program.inputs) {
            inputs.set(sig.reg);
            input_mask[sig.reg] = sig.mask;
            input_system[sig.reg] = sig.system;
            const auto id = std::to_string(sig.reg);
            if (!sig.system) {
                in += "float4 v" + id + (vertex ? " [[attribute(" : " [[user(locn") + id + ")]];\n";
            } else if (vertex) {
                check(!sig.index && sig.mask == 1);
                if (sig.system == vertex_id) {
                    check(!has_vertex_id && sig.name == "SV_VERTEXID");
                    has_vertex_id = true;
                } else {
                    check(sig.system == instance_id && !has_instance_id && sig.name == "SV_INSTANCEID");
                    has_instance_id = true;
                }
            } else {
                check(sig.system == position_id && sig.name == "SV_POSITION" && !sig.index && !position);
                position = true;
                in += "float4 v" + id + " [[position]];\n";
            }
        }
        for (const auto& sig : program.outputs) {
            outputs.set(sig.reg);
            output_mask[sig.reg] = sig.mask;
            const auto id = std::to_string(sig.reg);
            if (!vertex) {
                check(sig.reg == sig.index && sig.name == "SV_TARGET" && (!sig.system || sig.system == 64));
                out += "float4 v" + id + " [[color(" + id + ")]];\n";
            } else if (sig.system == 1) {
                check(!position && !sig.index && sig.mask == 15 && sig.name == "SV_POSITION");
                position = true;
                out += "float4 v" + id + " [[position]];\n";
            } else {
                check(!sig.system);
                out += "float4 v" + id + " [[user(locn" + id + ")]];\n";
            }
        }
        if (compute) check(inputs.none() && outputs.none());
        else check(vertex ? position : outputs.any());
        // Floating-point arithmetic flushes subnormal operands and results.
        // Bitwise moves must preserve their payloads. min/max must return the
        // non-NaN operand, including for saturation of a NaN to zero.
        program.msl = R"(#include <metal_stdlib>
using namespace metal;
inline float4 tm_constant(constant float4* data, uint length, uint index) {
    if (index >= length) return float4(0.0f);
    return data[index];
}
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
// Clamp before casting, because overflow and NaN conversions in Metal
// need not agree with the SM4 saturating conversion rules.
inline float4 tm_ftoi(float4 x) {
    x = select(x,float4(0),isnan(x));
    int4 i = int4(clamp(x,-2147483648.0f,2147483520.0f));
    return as_type<float4>(select(i,int4(2147483647),x >= 2147483648.0f));
}
inline float4 tm_ftou(float4 x) {
    x = select(x,float4(0),isnan(x));
    uint4 i = uint4(clamp(x,0.0f,4294967040.0f));
    return as_type<float4>(select(i,uint4(0xffffffffu),x >= 4294967296.0f));
}
// An R32_FLOAT SRV of a depth allocation has one physical component.
// Use a typed Metal depth parameter so G/B never replicate the depth.
#ifndef TM_DEPTH_MASK
#define TM_DEPTH_MASK 0u
#endif
template<bool D> struct tm_view { using type = texture2d<float>; };
template<> struct tm_view<true> { using type = depth2d<float>; };
inline float4 tm_channels(float d) { return float4(d,0.0f,0.0f,1.0f); }
inline float4 tm_channels(float4 rgba) { return rgba; }
// Compare the reference independently at each texel, then filter the
// pass/fail values. The scalar is replicated to every written lane.
inline float4 tm_compare(depth2d<float> tex, sampler s, float2 uv, float ref) {
    return float4(tex.sample_compare(s,uv,ref));
}
inline float4 tm_compare_lz(depth2d<float> tex, sampler s, float2 uv, float ref) {
    return float4(tex.sample_compare(s,uv,ref,level(0.0f)));
}
// Only an unbound comparison SRV uses the ordinary texture specialization.
// A NULL resource returns zero even if the sampler comparison is ALWAYS.
inline float4 tm_compare(texture2d<float>, sampler, float2, float) { return float4(0.0f); }
inline float4 tm_compare_lz(texture2d<float>, sampler, float2, float) { return float4(0.0f); }
inline float4 tm_load(depth2d<float> tex, uint4 p, uint alpha) {
    if (p.w >= tex.get_num_mip_levels() || p.x >= tex.get_width(p.w) || p.y >= tex.get_height(p.w))
        return float4(0,0,0,float(alpha));
    return tm_channels(tex.read(p.xy,p.w));
}
inline float4 tm_load(texture2d<float> tex, uint4 p, uint alpha) {
    if (p.w >= tex.get_num_mip_levels() || p.x >= tex.get_width(p.w) || p.y >= tex.get_height(p.w))
        return float4(0,0,0,float(alpha));
    return tex.read(p.xy,p.w);
}
template<typename T>
inline float4 tm_load(texture2d<T,access::read> tex, uint4 p, uint alpha) {
    if (p.w >= tex.get_num_mip_levels() || p.x >= tex.get_width(p.w) || p.y >= tex.get_height(p.w))
        return as_type<float4>(uint4(0,0,0,alpha));
    return as_type<float4>(tex.read(p.xy,p.w));
}
inline float4 tm_load(texture2d_array<float> tex, uint4 p, uint alpha) {
    if (p.w >= tex.get_num_mip_levels() || p.x >= tex.get_width(p.w) ||
        p.y >= tex.get_height(p.w) || p.z >= tex.get_array_size())
        return float4(0,0,0,float(alpha));
    return tex.read(p.xy,p.z,p.w);
}
)";

        if (compute) program.msl += R"(
// UAV views expose only their selected mip level. Missing components
// use the same defaults as ld, including outside a partial threadgroup.
template<typename T, access A>
inline float4 tm_uav_read(texture2d<T,A> tex, uint4 p, uint alpha) {
    if (p.x >= tex.get_width() || p.y >= tex.get_height())
        return as_type<float4>(uint4(0,0,0,alpha));
    return as_type<float4>(tex.read(p.xy));
}
template<typename T, access A, typename V>
inline void tm_uav_write(texture2d<T,A> tex, uint4 p, V value) {
    if (p.x < tex.get_width() && p.y < tex.get_height()) tex.write(value,p.xy);
}
// Each descriptor holds a first DWORD, a record count and a DWORD stride.
// A raw view is one record as long as its visible range. Check addresses
// before adding the view base, so wrapped guest offsets stay out of bounds.
inline uint tm_word(device const uint* p) { return *p; }
inline uint tm_word(device uint* p) { return *p; }
inline void tm_assign(device uint* p, uint v) { *p = v; }
// Once a UAV has atomic accesses, use the same representation for its
// ordinary loads and stores. Shared memory uses this representation too.
template<typename P> inline uint tm_word(P p) {
    return atomic_load_explicit(p,memory_order_relaxed);
}
template<typename P> inline void tm_assign(P p, uint v) {
    atomic_store_explicit(p,v,memory_order_relaxed);
}
template<typename P> inline uint4 tm_read_words(P base, uint4 bounds, uint element, uint offset) {
    uint4 data = 0u;
    uint lane = offset >> 2;
    if (element >= bounds.y || (offset & 3u) || lane >= bounds.z) return data;
    uint index = bounds.x + element*bounds.z + lane;
    for (uint i = 0; i < min(4u,bounds.z-lane); ++i) data[i] = tm_word(base+index+i);
    return data;
}
template<typename P> inline void tm_write_words(P base, uint4 bounds, uint element, uint offset,
                                                uint4 data, uint length) {
    uint lane = offset >> 2;
    if (element >= bounds.y || (offset & 3u) || lane >= bounds.z) return;
    uint index = bounds.x + element*bounds.z + lane;
    for (uint i = 0; i < min(length,bounds.z-lane); ++i) tm_assign(base+index+i,data[i]);
}
template<typename P> inline uint tm_atomic(P base, uint4 bounds, uint2 address, uint op, uint a, uint b) {
    uint lane = address.y >> 2;
    if (address.x >= bounds.y || (address.y & 3u) || lane >= bounds.z) return 0u;
    P p = base + bounds.x + address.x*bounds.z + lane;
    switch (op) {
        case 169: case 181: return atomic_fetch_and_explicit(p,a,memory_order_relaxed);
        case 170: case 182: return atomic_fetch_or_explicit(p,a,memory_order_relaxed);
        case 171: case 183: return atomic_fetch_xor_explicit(p,a,memory_order_relaxed);
        case 173: case 180: return atomic_fetch_add_explicit(p,a,memory_order_relaxed);
        case 176: case 188: return atomic_fetch_max_explicit(p,a,memory_order_relaxed);
        case 177: case 189: return atomic_fetch_min_explicit(p,a,memory_order_relaxed);
        case 184: return atomic_exchange_explicit(p,a,memory_order_relaxed);
        case 172: case 185: {
            // A weak CAS may fail spuriously. Retry the original comparison
            // only while the observed word still equals the expected word.
            uint old = a;
            while (old == a && !atomic_compare_exchange_weak_explicit(
                p,&old,b,memory_order_relaxed,memory_order_relaxed)) {}
            return old;
        }
        default: {
            // Signed min/max update a word also accessed by unsigned ops.
            // Compare signed values but preserve the exact stored bits.
            uint old = tm_word(p);
            for (;;) {
                int x = as_type<int>(old), y = as_type<int>(a);
                uint v = as_type<uint>((op == 174 || op == 186) ? max(x,y) : min(x,y));
                if (atomic_compare_exchange_weak_explicit(p,&old,v,memory_order_relaxed,memory_order_relaxed))
                    return old;
            }
        }
    }
}
)";
        if (!in.empty()) program.msl += "struct Inputs {\n" + in + "};\n";
        if (!compute) program.msl += "struct Outputs {\n" + out + "};\n";
        stage_in = !in.empty();
    }

    void parameters() {
        if (program.texture_atomics) program.msl += R"(
// A UAV using any atomic op is linearized for the entire dispatch, so
// ordinary reads and writes observe exactly the same data after a sync.
// Check true texel bounds before converting coordinates into byte offsets.
struct tm_atomic_plane {
    device atomic_uint* words;
    uint4 shape; // width, height, padded DWORD pitch, unused
};
inline uint tm_atomic(tm_atomic_plane view, uint2 p, uint op, uint a, uint b) {
    if (any(p >= view.shape.xy)) return 0u;
    return tm_atomic(view.words,uint4(0,view.shape.yz,0),uint2(p.y,p.x*4u),op,a,b);
}
inline float4 tm_uav_read(tm_atomic_plane view, uint4 p, uint alpha) {
    uint v = 0u;
    if (all(p.xy < view.shape.xy)) v = tm_word(view.words+p.y*view.shape.z+p.x);
    return as_type<float4>(uint4(v,0,0,alpha));
}
template<typename V> inline void tm_uav_write(tm_atomic_plane view, uint4 p, V value) {
    if (all(p.xy < view.shape.xy)) tm_assign(view.words+p.y*view.shape.z+p.x,as_type<uint>(value.x));
}
)";
        program.msl += vertex ? "vertex Outputs tm_vertex(" :
                       compute ? "kernel void tm_compute(" : "fragment Outputs tm_pixel(";
        if (stage_in) program.msl += "Inputs src [[stage_in]]";
        bool comma = stage_in;
        auto parameter = [&](std::string_view declaration) {
            if (comma) program.msl += ", ";
            program.msl += declaration;
            comma = true;
        };
        // Input assembly offsets affect Metal IDs. D3D11 generates IDs
        // before adding the start/base offsets to vertex fetch addresses.
        if (thread_mask[0]) parameter("uint3 tm_thread0 [[thread_position_in_grid]]");
        if (thread_mask[1]) parameter("uint3 tm_thread1 [[threadgroup_position_in_grid]]");
        if (thread_mask[2]) parameter("uint3 tm_thread2 [[thread_position_in_threadgroup]]");
        if (thread_mask[3]) parameter("uint tm_flat [[thread_index_in_threadgroup]]");
        if (has_vertex_id) parameter("uint tm_vid [[vertex_id]]");
        if (has_instance_id) parameter("uint tm_iid [[instance_id]]");
        program.generated_ids = has_vertex_id || has_instance_id;
        // Slot zero carries draw ID bases, default-alpha flags and the
        // actual element counts of the current stage's constant buffers.
        if (program.generated_ids || program.loads || used_constants)
            parameter("constant uint* tm_stage [[buffer(0)]]");
        if (buffer_access) parameter("constant uint4* tm_bounds [[buffer(25)]]");
        for (unsigned i = 0; i < 8; ++i) {
            const auto slot = std::to_string(i);
            if (program.buffer_inputs[i].used) {
                program.msl += ", device const uint* tb" + slot + " [[buffer(" + std::to_string(i+9) + ")]]";
            }
            if (program.buffer_outputs[i].used) {
                program.msl += atomic_uavs[i] ? ", device atomic_uint* ub" : ", device uint* ub";
                program.msl += slot + " [[buffer(" + std::to_string(i+17) + ")]]";
            }
            if (program.constants[i]) {
                if (comma) program.msl += ", ";
                // Stage constants use 1..8. IA streams are remapped above them.
                program.msl += "constant float4* cb" + slot + " [[buffer(" + std::to_string(i+1) + ")]]";
                comma = true;
            }
            if ((program.textures | program.loads) & (1u << i)) {
                if (comma) program.msl += ", ";
                const auto bit = 1u << i;
                if (program.srv_types[i] != Component::Float) {
                    program.msl += "texture2d<" + scalar(program.srv_types[i]) + ", access::read>";
                } else if ((program.cube_textures | program.array_textures) & bit) {
                    program.msl += program.cube_textures & bit ? "texturecube" : "texture2d";
                    if (program.array_textures & bit) program.msl += "_array";
                    program.msl += "<float>";
                } else {
                    program.msl += "tm_view<(TM_DEPTH_MASK & " + std::to_string(bit) + "u) != 0u>::type";
                }
                program.msl += " t" + slot + " [[texture(" + slot + ")]]";
                comma = true;
            }
            if (program.texture_atomics & (1u << i)) {
                parameter("device atomic_uint* plane" + slot + " [[buffer(" + std::to_string(i+17) + ")]]");
            } else if ((program.stores | program.uav_loads) & (1u << i)) {
                if (comma) program.msl += ", ";
                const auto access = !(program.stores & (1u << i)) ? "read" :
                                    (program.uav_loads & (1u << i)) ? "read_write" : "write";
                program.msl += "texture2d<" + scalar(program.uav_types[i]) + ", access::" + access + "> u" + slot +
                               " [[texture(" + std::to_string(i+8) + ")]]";
                comma = true;
            }
            if (program.samplers & (1u << i)) {
                if (comma) program.msl += ", ";
                program.msl += "sampler s" + slot + " [[sampler(" + slot + ")]]";
                comma = true;
            }
        }
        program.msl += compute ? ") {\n" : ") {\nOutputs dst = {};\n";
        for (unsigned i = 0; i < 8; ++i) {
            if (!(program.texture_atomics & (1u << i))) continue;
            const auto slot = std::to_string(i);
            program.msl += "tm_atomic_plane u" + slot + " = {plane" + slot +
                           ",tm_bounds[" + std::to_string(i+8) + "]};\n";
        }
        if (program.loads) program.msl += "const uint tm_implicit_alpha = tm_stage[2];\n";
        if (shared_words)
            program.msl += "threadgroup atomic_uint tm_group[" + std::to_string(shared_words) + "];\n";
        // Register lifetimes span branches. The zero initializer keeps
        // unused vector lanes well defined in the generated Metal code.
        for (unsigned i = 0; i < temporaries; ++i)
            program.msl += "float4 r" + std::to_string(i) + " = float4(0.0f);\n";
    }

    static unsigned operand(Words& words, Dword shape, unsigned limit = 8) {
        const auto token = words.read();
        // TPF encodes non-vector resource/sampler/UAV/TGSM operands with
        // either 0-component (D3DCompile) or 1-component (vkd3d-shader),
        // with selection/mask/swizzle bits [11:2] required to be zero.
        const bool non_vector = (shape & 0xfffu) == 0;
        check(non_vector ? (token & ~1u) == shape : token == shape);
        const auto index = words.read();
        check(index < limit);
        return index;
    }

    // Assign slots on first use, independently for each namespace.
    // The Metal ABI reserves up to eight active bindings of each kind.
    static unsigned binding(std::array<std::uint8_t,8>& slots, unsigned& count, unsigned guest) {
        for (unsigned i = 0; i < count; ++i)
            if (slots[i] == guest) return i;
        check(count < slots.size());
        slots[count] = static_cast<std::uint8_t>(guest);
        return count++;
    }

    unsigned resource(unsigned guest, bool buffer) {
        check(guest < resources.size());
        const auto& desc = resources[guest];
        check(buffer ? desc.buffer.stride != 0 : desc.dimension != 0);
        const auto slot = binding(program.resource_slots,used_textures,guest);
        if (buffer) {
            if (!program.buffer_inputs[slot].stride) program.buffer_inputs[slot] = desc.buffer;
        } else {
            program.srv_types[slot] = desc.component;
            if (desc.dimension == 8 || desc.dimension == 10) program.array_textures |= 1u << slot;
            if (desc.dimension == 6 || desc.dimension == 10) program.cube_textures |= 1u << slot;
        }
        return slot;
    }

    void declaration(unsigned opcode, Dword controls, Words& words) {
        check(body.empty());
        if (compute && opcode == 155) { // dcl_thread_group x,y,z
            check(!controls && !program.threads[0]);
            for (auto& dim : program.threads) {
                dim = words.read();
                check(dim && dim <= 1024);
            }
            const auto [x,y,z] = program.threads;
            check(z <= 64 && x*y*z <= 1024);
            return;
        }
        if (compute && (opcode == 159 || opcode == 160)) { // dcl_tgsm_raw / structured
            const auto slot = operand(words,0x11f000,8192);
            const auto bytes = words.read();
            const auto records = opcode == 159 ? 1u : words.read();
            check(!controls && records && bytes && !(bytes & 3) && records <= (8192-shared_words)/(bytes/4));
            for (const auto& range : shared) check(range.slot != slot);
            shared.push_back({slot,shared_words,records,bytes/4,opcode == 159});
            shared_words += records*(bytes/4);
            return;
        }
        if (compute && (opcode == 157 || opcode == 158 || opcode == 161 || opcode == 162)) {
            const bool output = opcode <= 158;
            const bool raw = opcode == 157 || opcode == 161;
            const auto slot = output ? operand(words,0x11e000) : operand(words,0x107000,resources.size());
            check(!controls && !(output ? declared_uavs.test(slot) : resources[slot].declared()));
            const auto stride = raw ? 4u : words.read();
            check(stride && !(stride & 3) && stride <= 2048);
            auto& type = output ? program.buffer_outputs[slot] : resources[slot].buffer;
            type = {stride,raw,false};
            if (output) declared_uavs.set(slot);
            return;
        }
        if (compute && opcode == 156) { // dcl_uav_typed texture2d
            const auto slot = operand(words,0x11e000);
            check(controls == 3 && !declared_uavs[slot]);
            declared_uavs.set(slot);
            program.uav_types[slot] = component_type(words.read());
            return;
        }
        if (compute && opcode == 95) { // dcl_input vThread*
            check(!controls);
            const auto token = words.read();
            if ((token & ~1u) == 0x24000) {
                check(!thread_mask[3]);
                thread_mask[3] = 1;
            } else {
                const auto kind = token >> 12;
                const auto mask = (token >> 4) & 7;
                check(kind >= 32 && kind <= 34 && (token & 0xf8fu) == 2 && mask && !thread_mask[kind-32]);
                thread_mask[kind-32] = mask;
            }
            return;
        }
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
        if (opcode == 89) { // dcl_constantbuffer cbN[size]
            const auto buffer = operand(words,0x208e46,constant_sizes.size());
            const auto size = words.read();
            check(controls <= 1 && !constant_sizes[buffer] && size <= 4096);
            constant_sizes[buffer] = size ? size : 4096; // zero denotes an unknown declaration length
            dynamic_constants[buffer] = controls != 0;
            return;
        }
        if (opcode == 88 || opcode == 90) {
            if (opcode == 88) { // dcl_resource
                const auto index = operand(words,0x107000,resources.size());
                const auto type = component_type(words.read());
                check(!resources[index].declared() && type != Component::Unorm &&
                      (controls == 3 || (type == Component::Float &&
                       (controls == 6 || controls == 8 || controls == 10))));
                resources[index].dimension = controls;
                resources[index].component = type;
            } else { // dcl_sampler mode_default or mode_comparison
                const auto index = operand(words,0x106000,samplers.size());
                check(controls <= 1 && !samplers[index]);
                samplers.set(index);
                comparison_samplers[index] = controls != 0;
            }
            return;
        }
        const bool input = opcode == 95 || opcode == 96 || opcode == 98 || opcode == 100;
        const auto token = words.read(), index = words.read();
        check((token & ~0xf0u) == (input ? 0x101002u : 0x102002u) && index < 8);
        const auto mask = (token >> 4) & 15;
        if (input) {
            check(inputs[index] && !declared_in[index] && mask && !(mask & ~input_mask[index]));
            // A shader may consume only position.xy from the full
            // rasterizer position. References still need declared lanes.
            input_mask[index] = mask;
            if (input_system[index]) {
                // dcl_input_sgv or dcl_input_ps_siv (D3DCompile emits linearNoPerspective=4;
                // vkd3d-shader 2.2 emits linear=2 for SV_Position; Metal [[position]] is fixed-function).
                check(vertex ? opcode == 96 && !controls
                             : opcode == 100 && (controls == 4 || controls == 2));
                check(words.read() == input_system[index]);
            } else {
                check(vertex ? opcode == 95 && !controls : opcode == 98 && controls == 2);
            }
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

    Source source(Words& words, bool scalar = false, bool allow_modifiers = true) {
        auto token = words.read();
        unsigned modifier = 0;
        if (token & 0x80000000u) {
            check(allow_modifiers);
            token &= 0x7fffffffu;
            const auto extension = words.read();
            check((extension & ~0xc0u) == 1); // NEG, ABS, ABSNEG, no further extensions
            modifier = extension >> 6;
        }
        Source result;
        auto& expr = result.value;
        if (compute && (token & ~1u) == 0x24000) {
            check(thread_mask[3]);
            expr = scalar ? "as_type<float>(tm_flat)" : "as_type<float4>(uint4(tm_flat))";
        } else if (token == 0x4001) {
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
            const bool swizzled = (token & 15u) == 6u;
            const unsigned lane = (token >> 4) & 3u;
            const bool replicated = swizzled && ((token >> 4) & 0xffu) == lane * 0x55u;
            check(select || (scalar ? replicated : swizzled));
            const auto shape = token & ~0xfffu;
            const bool thread = compute && ((shape >= 0x20000 && shape <= 0x22000) || shape == 0x24000);
            const auto index = thread ? (shape == 0x24000 ? 3u : (shape >> 12) - 32u) : words.read();
            unsigned valid = 15;
            if (thread) {
                valid = thread_mask[index];
                check(valid != 0);
                expr = index == 3 ? "as_type<float4>(uint4(tm_flat,0u,0u,0u))"
                                  : "as_type<float4>(uint4(tm_thread" + std::to_string(index) + ",0u))";
            } else if (shape == 0x208000 || shape == 0x4208000 || shape == 0x6208000) {
                check(index < constant_sizes.size() && constant_sizes[index]);
                const auto slot = binding(program.constant_slots,used_constants,index);
                auto& count = program.constants[slot];
                std::string element;
                if (shape == 0x208000) {
                    const auto vector = words.read();
                    check(vector < constant_sizes[index]);
                    count = std::max(count,std::uint16_t(vector+1));
                    element = std::to_string(vector) + "u";
                } else {
                    check(dynamic_constants[index]);
                    const auto base = shape == 0x6208000 ? words.read() : 0u;
                    // D3D11 §7.5. Only initialized scalar temporaries
                    // here. Indexable temp arrays require separate lowering.
                    check((field(words.data,0) & ~0xfffu) == 0x100000);
                    element = "as_type<uint>(" + source(words,true,false).value + ")";
                    if (base) element += " + " + std::to_string(base) + "u";
                    count = static_cast<std::uint16_t>(constant_sizes[index]);
                }
                expr = "tm_constant(cb" + std::to_string(slot) + ",tm_stage[" +
                       std::to_string(3+slot) + "]," + element + ")";
            } else if (shape == 0x100000) {
                check(index < temporaries);
                valid = written[index];
                expr = "r" + std::to_string(index);
            } else {
                check(shape == 0x101000 && index < 8 && declared_in[index]);
                valid = input_mask[index];
                if (input_system[index] == vertex_id)
                    expr = "as_type<float4>(uint4(tm_vid-tm_stage[0]))";
                else if (input_system[index] == instance_id)
                    expr = "as_type<float4>(uint4(tm_iid-tm_stage[1]))";
                else expr = "src.v" + std::to_string(index);
            }
            if (select || scalar) {
                check(valid & (1u << lane));
                expr += std::string(".") + "xyzw"[lane];
                if (!scalar) expr = "float4(" + expr + ")";
            } else {
                expr += swizzle(token);
                for (unsigned c = 0; c < 4; ++c)
                    if (!(valid & (1u << ((token >> (4 + 2 * c)) & 3))))
                        result.available &= ~(1u << c);
            }
        }
        if (modifier & 2) expr = "fabs(" + expr + ")";
        if (modifier & 1) expr = "(-" + expr + ")";
        return result;
    }

    std::string sample(Words& words, Dword opcode) {
        const bool compare = opcode == 70 || opcode == 71;
        const bool explicit_lod = opcode == 71 || opcode == 72;
        check(explicit_lod || (!vertex && !compute)); // only fragments provide implicit gradients
        const auto coordinates = source(words);
        const auto shape = words.read();
        if (compare) check(shape == 0x10700a || shape == 0x107006 || shape == 0x107e46); // red channel
        else check((shape & ~0xff0u) == 0x107006);
        const auto texture = resource(words.read(),false);
        check(program.srv_types[texture] == Component::Float);
        const auto guest = operand(words,0x106000,samplers.size());
        check(samplers[guest] && compare == comparison_samplers[guest]);
        const auto sampler = binding(program.sampler_slots,used_samplers,guest);
        program.textures |= 1u << texture;
        program.samplers |= 1u << sampler;
        const auto view = "t" + std::to_string(texture);
        const bool array = program.array_textures & (1u << texture);
        const bool cube = program.cube_textures & (1u << texture);
        const auto position = coordinates.read(cube ? (array ? 15 : 7) : (array ? 7 : 3));
        auto arguments = "s" + std::to_string(sampler) + ", (" + position + (cube ? ").xyz" : ").xy");
        if (compare) {
            check(!cube && !array); // currently D32_FLOAT 2D only
            program.comparison_textures |= 1u << texture;
            program.comparison_samplers |= 1u << sampler;
            const std::string call = explicit_lod ? "tm_compare_lz(" : "tm_compare(";
            return call + view + "," + arguments + "," + source(words,true).value + ")";
        }
        if (array) {
            // Array indices are expressed in cubes for cube-array views.
            const auto axis = cube ? ").w" : ").z";
            arguments += ", uint(clamp(rint((" + position + axis + "),0.0f,float(" +
                         view + ".get_array_size()-1u)))";
        }
        if (explicit_lod) arguments += ", level(" + source(words,true).value + ")";
        return "tm_channels(" + view + ".sample(" + arguments + "))" + swizzle(shape);
    }

    std::string load(Words& words) {
        auto coords = source(words,false,false);
        const auto shape = words.read();
        check((shape & ~0xff0u) == 0x107006);
        const auto texture = resource(words.read(),false);
        const bool array = program.array_textures & (1u << texture);
        check(!(program.cube_textures & (1u << texture))); // ld has no cube addressing
        program.loads |= 1u << texture;
        const auto slot = std::to_string(texture);
        // Post-swizzle address.w holds the mip level. Address.z holds
        // the array slice only for a Texture2DArray.
        return "tm_load(t" + slot + ",as_type<uint4>(" + coords.read(array ? 15 : 11) +
               "),(tm_implicit_alpha>>" + slot + ")&1u)" + swizzle(shape);
    }

    std::string load_uav(Words& words) {
        const auto address = source(words,false,false).read(3);
        const auto shape = words.read(), index = words.read();
        check((shape & ~0xff0u) == 0x11e006 && index < 8 && declared_uavs[index] &&
              !program.buffer_outputs[index].stride && program.uav_types[index] != Component::Unorm);
        program.uav_loads |= 1u << index;
        const auto one = program.uav_types[index] == Component::Float ? "0x3f800000u" : "1u";
        return "tm_uav_read(u" + std::to_string(index) + ",as_type<uint4>(" +
            address + ")," + one + ")" + swizzle(shape);
    }

    const GroupRange& group_range(unsigned slot) const {
        for (const auto& range : shared)
            if (range.slot == slot) return range;
        throw Invalid{};
    }

    static std::string group_operand(const GroupRange& range) {
        return "tm_group,uint4(" + std::to_string(range.first) + "u," + std::to_string(range.records) +
               "u," + std::to_string(range.stride) + "u,0u),";
    }

    std::string group_operand(unsigned slot, bool structured) const {
        const auto& range = group_range(slot);
        check(structured != range.raw);
        return group_operand(range);
    }

    std::string buffer_operand(bool structured, bool output, unsigned slot) {
        if (!output) slot = resource(slot,true);
        check(compute && slot < 8);
        auto& type = (output ? program.buffer_outputs : program.buffer_inputs)[slot];
        check(type.stride && structured != type.raw);
        buffer_access = type.used = true;
        return std::string(output ? "ub" : "tb") + std::to_string(slot) +
               ",tm_bounds[" + std::to_string(slot + (output ? 8u : 0u)) + "],";
    }

    std::string buffer_address(Words& words, bool structured) {
        auto scalar = [&] { return "as_type<uint>(" + source(words,true,false).value + ")"; };
        const auto element = structured ? scalar() : "0u";
        return element + "," + scalar();
    }

    std::string buffer_load(Words& words, bool structured) {
        const auto address = buffer_address(words,structured);
        const auto token = words.read(), slot = words.read();
        const auto reg = token & ~0xff0u;
        check(reg == 0x107006 || reg == 0x11e006 || reg == 0x11f006);
        const auto params = reg == 0x11f006 ? group_operand(slot,structured) :
                                              buffer_operand(structured,reg == 0x11e006,slot);
        return "as_type<float4>(tm_read_words(" + params + address + "))" + swizzle(token);
    }

    void store_buffer(Words& words, bool structured) {
        const auto token = words.read(), slot = words.read();
        const auto mask = (token >> 4) & 15;
        const bool group = (token & ~0xf0u) == 0x11f002;
        check((group || (token & ~0xf0u) == 0x11e002) && mask && !(mask & (mask+1)));
        const auto params = group ? group_operand(slot,structured) : buffer_operand(structured,true,slot);
        const auto address = buffer_address(words,structured);
        const auto value = source(words,false,false).read(mask);
        const auto lanes = mask == 1 ? 1 : mask == 3 ? 2 : mask == 7 ? 3 : 4;
        body += "tm_write_words(" + params + address + ",as_type<uint4>(" + value + ")," +
                std::to_string(lanes) + "u);\n";
        if (!group) buffer_store = true;
    }

    void atomic_operation(Words& words, unsigned opcode) {
        const bool immediate = opcode >= 180;
        unsigned temp = 0, mask = 0;
        if (immediate) {
            const auto dest = words.read();
            mask = (dest >> 4) & 15;
            temp = words.read();
            check((dest & ~0xf0u) == 0x100002 && temp < temporaries && std::has_single_bit(mask));
        }
        const auto kind = words.read(), slot = words.read();
        bool raw;
        std::string params;
        if ((kind & ~1u) == 0x11f000) {
            const auto& range = group_range(slot);
            raw = range.raw;
            params = group_operand(range);
        } else {
            check((kind & ~1u) == 0x11e000 && slot < 8 && declared_uavs[slot]);
            raw = program.buffer_outputs[slot].raw;
            if (program.buffer_outputs[slot].stride) {
                params = buffer_operand(!raw,true,slot);
                atomic_uavs.set(slot);
            } else {
                const auto type = program.uav_types[slot];
                check(type == Component::Uint || type == Component::Sint);
                program.texture_atomics |= 1u << slot;
                buffer_access = true;
                params = "u" + std::to_string(slot) + ",";
            }
            buffer_store = true;
        }
        const auto address = "as_type<uint4>(" + source(words,false,false).read(raw ? 1 : 3) + ")";
        const auto target = raw ? "uint2(0u," + address + ".x)" : address + ".xy";
        auto next = [&] { return "as_type<uint>(" + source(words,true,false).value + ")"; };
        const auto first = next();
        const auto second = opcode == 172 || opcode == 185 ? next() : "0u";
        const auto call = "tm_atomic(" + params + target + "," + std::to_string(opcode) +
                          "u," + first + "," + second + ")";
        if (immediate) {
            written[temp] |= mask;
            body += "r" + std::to_string(temp) + "." + "xyzw"[std::countr_zero(mask)] +
                    " = as_type<float>(" + call + ");\n";
        } else body += call + ";\n";
    }

    static bool comparison(Dword op) {
        return op == 24 || op == 29 || op == 49 || op == 57 || // eq, ge, lt, ne
               op == 32 || op == 33 || op == 34 || op == 39 || // ieq, ige, ilt, ine
               op == 79 || op == 80;                            // ult, uge
    }

    std::string compare(Dword opcode, Words& words, unsigned mask) {
        const bool fp = opcode == 24 || opcode == 29 || opcode == 49 || opcode == 57;
        const auto* conversion = fp ? "tm_ftz(" : opcode >= 79 ? "as_type<uint4>(" : "as_type<int4>(";
        auto next = [&] { return conversion + source(words,false,fp).read(mask) + ")"; };
        const auto a = next();
        const auto b = next();
        const auto* op = opcode == 24 || opcode == 32 ? " == " :
                         opcode == 57 || opcode == 39 ? " != " :
                         opcode == 49 || opcode == 34 || opcode == 79 ? " < " : " >= ";
        // DXBC writes an all-ones DWORD into each true lane.
        return "as_type<float4>(select(uint4(0u),uint4(0xffffffffu)," + a + op + b + "))";
    }

    void control(Dword opcode, Dword controls, Words& words) {
        check((declared_in & ~inputs).none() && outputs == declared_out);
        if (opcode == 13 || opcode == 31) { // discard, if
            check(controls == 0 || controls == 0x80);
            const auto test = "as_type<uint>(" + source(words,true,false).value +
                              (controls ? ") != 0u" : ") == 0u");
            if (opcode == 13) {
                check(!vertex && !compute);
                body += "if (" + test + ") discard_fragment();\n";
            } else {
                check(branches.size() < 64);
                branches.push_back({written,assigned});
                body += "if (" + test + ") {\n";
            }
            return;
        }
        check(!controls && !branches.empty());
        auto& branch = branches.back();
        if (opcode == 18) { // else
            check(!branch.has_else);
            // Save the true side and restore the masks from before IF.
            std::swap(branch.temporaries,written);
            std::swap(branch.outputs,assigned);
            branch.has_else = true;
            body += "} else {\n";
        } else { // endif, including the implicit empty false path
            for (unsigned i = 0; i < written.size(); ++i) written[i] &= branch.temporaries[i];
            for (unsigned i = 0; i < assigned.size(); ++i) assigned[i] &= branch.outputs[i];
            branches.pop_back();
            body += "}\n";
        }
    }

    std::string arithmetic(Dword opcode, Words& words, unsigned mask) {
        if (comparison(opcode)) return compare(opcode,words,mask);
        if (opcode == 55) { // movc
            const auto test = source(words,false,false).read(mask);
            const auto yes = source(words).read(mask);
            const auto no = source(words).read(mask);
            return "select(" + no + "," + yes + ",as_type<uint4>(" + test + ") != 0u)";
        }
        if (compute && opcode == 163) return load_uav(words);
        if (opcode == 165 || opcode == 167) return buffer_load(words,opcode == 167);
        if (opcode == 1 || opcode == 30 || opcode == 41 || opcode == 60 || opcode == 85 || opcode == 87) {
            // Integer add wraps modulo 2^32. Shift counts use the low five bits.
            const auto a = "as_type<uint4>(" + source(words,false,false).read(mask) + ")";
            auto b = "as_type<uint4>(" + source(words,false,false).read(mask) + ")";
            if (opcode == 41 || opcode == 85) b = "(" + b + " & 31u)";
            const auto op = opcode == 1 ? " & " : opcode == 30 ? " + " : opcode == 41 ? " << " :
                            opcode == 60 ? " | " : opcode == 85 ? " >> " : " ^ ";
            return "as_type<float4>(" + a + op + b + ")";
        }
        if (opcode == 27 || opcode == 28) // ftoi, ftou
            return std::string(opcode == 27 ? "tm_ftoi(" : "tm_ftou(") + source(words).read(mask) + ")";
        if (opcode == 43 || opcode == 86) // itof, utof
            return std::string("float4(as_type<") + (opcode == 43 ? "int4>(" : "uint4>(") +
                   source(words,false,false).read(mask) + "))";
        if (opcode == 45) return load(words);
        if (opcode == 54) return source(words).read(mask); // mov
        if (opcode >= 69 && opcode <= 72) return sample(words,opcode);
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
        if (opcode == 13 || opcode == 18 || opcode == 21 || opcode == 31)
            return control(opcode,controls,words);
        if (compute && opcode == 190) { // sync[_ugroup|_uglobal][_g]_t
            // A threadgroup barrier may not occur in divergent flow.
            // Conservatively reject branches until uniformity is proven.
            check(program.threads[0] && branches.empty() && (controls & 1) &&
                  (controls & 14) && !(controls & ~15u) && (controls & 12) != 12);
            // Without a globally coherent UAV declaration, _uglobal is
            // scoped to this group as well (D3D11 §22.17.7).
            std::string flags;
            if (controls & 2) flags = "mem_flags::mem_threadgroup";
            if (controls & 12) {
                if (!flags.empty()) flags += "|";
                flags += "mem_flags::mem_device|mem_flags::mem_texture";
            }
            body += "threadgroup_barrier(" + flags + ");\n";
            return;
        }
        if (compute && ((opcode >= 169 && opcode <= 177) || (opcode >= 180 && opcode <= 189))) {
            check(!controls && program.threads[0]);
            return atomic_operation(words,opcode);
        }
        if (compute && (opcode == 166 || opcode == 168)) {
            check(!controls && program.threads[0]);
            return store_buffer(words,opcode == 168);
        }
        if (compute && opcode == 164) { // store_uav_typed
            const auto index = operand(words,0x11e0f2);
            check(!controls && declared_uavs[index] && !program.buffer_outputs[index].stride && program.threads[0]);
            const auto address = source(words,false,false).read(3);
            const auto type = program.uav_types[index];
            const bool integer = type == Component::Sint || type == Component::Uint;
            auto value = source(words,false,!integer).read(15);
            if (integer) value = "as_type<" + scalar(type) + "4>(" + value + ")";
            const auto uav = "u" + std::to_string(index);
            program.stores |= 1u << index;
            body += "tm_uav_write(" + uav + ",as_type<uint4>(" + address + ")," + value + ");\n";
            return;
        }
        if ((opcode >= 88 && opcode <= 90) || opcode == 95 || opcode == 96 || opcode == 98 ||
            opcode == 100 || opcode == 101 || opcode == 103 || opcode == 104 || opcode == 106 ||
            (opcode >= 155 && opcode <= 162))
            return declaration(opcode, controls, words);
        check(!(controls & ~4u) && (declared_in & ~inputs).none() && outputs == declared_out);
        const auto dest = words.read(), index = words.read();
        const bool temp = (dest & ~0xf0u) == 0x100002;
        const auto mask = (dest >> 4) & 15;
        check(mask);
        if (temp) check(index < temporaries);
        else check((dest & ~0xf0u) == 0x102002 && index < 8 && !(mask & ~output_mask[index]));

        if (comparison(opcode) || opcode == 1 || opcode == 27 || opcode == 28 || opcode == 30 || opcode == 41 ||
            opcode == 45 || opcode == 60 || opcode == 85 || opcode == 87 || opcode >= 163) check(!controls);
        auto expression = arithmetic(opcode, words, mask);
        if (controls & 4) expression = "tm_sat(" + expression + ")";
        std::string target;
        if (temp) {
            target = "r" + std::to_string(index);
            written[index] |= mask;
        } else {
            target = "dst.v" + std::to_string(index);
            assigned[index] |= mask;
        }
        std::string suffix;
        if (mask != 15) {
            suffix = ".";
            for (unsigned i = 0; i < 4; ++i)
                if (mask & (1u << i)) suffix += "xyzw"[i];
        }
        body.append(target).append(suffix).append(" = (").append(expression).append(")").append(suffix).append(";\n");
    }

    Program run(Parts parts, Stage stage) {
        program = {stage, signature(parts.input, true), signature(parts.output, false), {}};
        vertex = stage == Stage::Vertex;
        compute = stage == Stage::Compute;
        Words shader{parts.shader};
        const auto stage_token = vertex ? 0x10000u : compute ? 0x50000u : 0u;
        const auto version = shader.read();
        check((version & 0xffff0000u) == stage_token);
        const auto sm = version & 0xffffu;
        if (parts.extended) check(sm == 0x50u);
        else check(sm == 0x40u || sm == 0x41u || sm == 0x50u);
        program.model5 = sm == 0x50u;
        check(!compute || program.model5);
        interface();
        check(shader.read() * 4ull == parts.shader.size() && parts.shader.size() <= 65536);
        body.reserve(parts.shader.size() * 2);
        for (unsigned count = 0; count < 256; ++count) {
            const auto op = shader.read();
            const auto length = (op >> 24) & 127;
            check(length && !(op >> 31) && 4 * (length - 1) <= shader.data.size());
            if (op == 0x0100003e) { // ret
                check(shader.data.empty() && branches.empty() &&
                      (declared_in & ~inputs).none() && outputs == declared_out && assigned == output_mask);
                check(compute ? program.threads[0] && (program.stores || buffer_store) : outputs.any());
                parameters();
                // Only user inputs are supplied by an IA layout. System values
                // come directly from Metal's draw and rasterizer built-ins.
                if (vertex) std::erase_if(program.inputs,[](const Semantic& s) { return s.system != 0; });
                program.msl.append(body).append(compute ? "}\n" : "return dst;\n}\n");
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

ContainerVerifier set_container_verifier(ContainerVerifier verifier) noexcept {
    return g_container_verifier.exchange(verifier, std::memory_order_acq_rel);
}

ContainerVerifier container_verifier() noexcept {
    return g_container_verifier.load(std::memory_order_acquire);
}

std::optional<Program> translate(Bytes data, Stage stage, ContainerVerifier verifier) {
    try {
        return Lowering{}.run(split(data, verifier), stage);
    } catch (const Invalid&) {
        return std::nullopt;
    }
}

std::optional<Program> translate(Bytes data, Stage stage) {
    return translate(data, stage, container_verifier());
}

} // namespace transmute::win64::dxbc
