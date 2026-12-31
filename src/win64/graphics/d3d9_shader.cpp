#include "win64/graphics/d3d9_shader.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace transmute::win64::d3d9 {
namespace {

// Register types.
enum : unsigned {
    Temp = 0, Input = 1, Const = 2, Addr = 3, Texture = 3, RastOut = 4, AttrOut = 5, Output = 6,
    ConstInt = 7, ColorOut = 8, DepthOut = 9, SamplerReg = 10, Const2 = 11, Const3 = 12, Const4 = 13,
    ConstBool = 14, Loop = 15, TempHalf = 16, Misc = 17, Label = 18, Predicate = 19
};

// Opcodes.
enum : unsigned {
    Nop = 0, Mov, Add, Sub, Mad, Mul, Rcp, Rsq, Dp3, Dp4, Min, Max, Slt, Sge, Exp, Log, Lit, Dst, Lrp, Frc,
    M4x4, M4x3, M3x4, M3x3, M3x2, Call, CallNz, LoopOp, Ret, EndLoop, LabelOp, Dcl, Pow, Crs, Sgn, Abs, Nrm,
    SinCos, Rep, EndRep, If, Ifc, Else, EndIf, Break, Breakc, Mova, Defb, Defi,
    TexCoordOp = 64, TexKill, Tex, TexBem, TexBeml, TexReg2Ar, TexReg2Gb, TexM3x2Pad, TexM3x2Tex, TexM3x3Pad,
    TexM3x3Tex, Reserved0, TexM3x3Spec, TexM3x3VSpec, ExpP, LogP, Cnd, Def, TexReg2Rgb, TexDp3Tex,
    TexM3x2Depth, TexDp3, TexM3x3, TexDepth, Cmp, Bem, Dp2Add, Dsx, Dsy, TexLdd, Setp, TexLdl, BreakP,
    Phase = 0xfffd, Comment = 0xfffe, End = 0xffff
};

Param decode(Dword token, bool destination) {
    Param p;
    p.type = ((token >> 28) & 7) | ((token >> 8) & 0x18);
    p.reg = token & 0x7ff;
    p.relative = token & 0x2000;
    if (destination) {
        p.mask = (token >> 16) & 0xf;
        p.modifier = (token >> 20) & 0xf;
        const int shift = (token >> 24) & 0xf;
        p.shift = shift >= 8 ? shift - 16 : shift;
    } else {
        p.swizzle = (token >> 16) & 0xff;
        p.modifier = (token >> 24) & 0xf;
    }
    return p;
}

unsigned source_count(unsigned op) {
    switch (op) {
    case Nop: case Ret: case EndLoop: case EndRep: case Else: case EndIf: case Break: case Phase: return 0;
    case Mov: case Rcp: case Rsq: case Exp: case Log: case Lit: case Frc: case Abs: case Nrm: case Mova:
    case ExpP: case LogP: case Dsx: case Dsy: case Call: case LabelOp: case Rep: case If: case BreakP:
    case TexBem: case TexBeml: case TexReg2Ar: case TexReg2Gb: case TexReg2Rgb: case TexM3x2Pad: case TexM3x2Tex:
    case TexM3x3Pad: case TexM3x3Tex: case TexM3x3VSpec: case TexDp3Tex: case TexM3x2Depth: case TexDp3:
    case TexM3x3: return 1;
    case Add: case Sub: case Mul: case Dp3: case Dp4: case Min: case Max: case Slt: case Sge: case Dst:
    case M4x4: case M4x3: case M3x4: case M3x3: case M3x2: case Pow: case Crs: case CallNz: case LoopOp:
    case Ifc: case Breakc: case TexM3x3Spec: case Bem: case Setp: case TexLdl: return 2;
    case Mad: case Lrp: case Cnd: case Cmp: case Dp2Add: return 3;
    case TexLdd: return 4;
    default: return 0;
    }
}

bool has_destination(unsigned op) {
    switch (op) {
    case Nop: case Call: case CallNz: case LoopOp: case Ret: case EndLoop: case LabelOp: case Rep: case EndRep:
    case If: case Ifc: case Else: case EndIf: case Break: case Breakc: case BreakP: case Phase: return false;
    default: return true;
    }
}

} // namespace

std::optional<Program> parse(std::span<const Dword> tokens) {
    if (tokens.empty()) return {};
    Program p;
    const auto version = tokens[0];
    if ((version >> 16) == 0xfffe) p.pixel = false;
    else if ((version >> 16) == 0xffff) p.pixel = true;
    else return {};
    p.major = (version >> 8) & 0xff;
    p.minor = version & 0xff;
    const auto v = p.version();
    if (p.pixel ? !(v == 0x100 || v == 0x101 || v == 0x102 || v == 0x103 || v == 0x104 || v == 0x200 ||
                    v == 0x201 || v == 0x300)
                : !(v == 0x101 || v == 0x200 || v == 0x201 || v == 0x300)) return {};
    // Comment payloads can be much larger than the instruction stream.
    p.code.reserve(std::min<std::size_t>(tokens.size() / 4, 256));
    std::size_t i = 1;
    bool ended = false;
    while (i < tokens.size()) {
        const auto token = tokens[i];
        const unsigned op = token & 0xffff;
        if (op == End) { ++i; ended = true; break; }
        if (op == Comment) {
            const auto length = (token >> 16) & 0x7fff;
            i += 1 + length;
            continue;
        }
        Instruction in;
        in.opcode = op;
        in.controls = (token >> 16) & 0xff;
        in.predicated = token & 0x10000000;
        in.coissue = token & 0x40000000;
        std::size_t length = 0;
        if (p.major >= 2) length = (token >> 24) & 0xf;
        else if (op == Def) length = 5;
        else {
            while (i + 1 + length < tokens.size() && (tokens[i + 1 + length] & 0x80000000)) ++length;
        }
        if (i + 1 + length > tokens.size()) return {};
        const auto* args = tokens.data() + i + 1;
        std::size_t k = 0;
        auto relative = [&](Param& param) {
            if (!param.relative) return true;
            if (p.major < 2) {
                // vs_1_1 indexes constants with a0.x implicitly.
                param.rel_type = Addr;
                param.rel_reg = 0;
                param.rel_component = 0;
                return true;
            }
            if (k >= length) return false;
            const auto r = decode(args[k++], false);
            param.rel_type = r.type;
            param.rel_reg = r.reg;
            param.rel_component = r.swizzle & 3;
            return true;
        };
        if (op == Dcl) {
            if (length < 2) return {};
            const auto usage = args[0];
            in.dst = decode(args[1], true);
            in.dcl.usage = usage & 0x1f;
            in.dcl.index = (usage >> 16) & 0xf;
            in.dcl.reg = in.dst->reg;
            in.dcl.mask = in.dst->mask;
            in.texture_type = (usage >> 27) & 0xf;
            const auto type = in.dst->type;
            if (type == SamplerReg) {
                if (in.dst->reg >= 16) return {};
                p.samplers[in.dst->reg] = in.texture_type;
            } else if (type == Input || (p.pixel && type == Texture)) {
                if (p.pixel && p.major < 3) {
                    in.dcl.usage = type == Texture ? Usage::TexCoord : Usage::Color;
                    in.dcl.index = in.dst->reg;
                }
                p.inputs.push_back(in.dcl);
            } else if (type == Output) {
                p.outputs.push_back(in.dcl);
            } else if (!(type == Misc)) return {};
        } else if (op == Def || op == Defi || op == Defb) {
            if (length < (op == Defb ? 2u : 5u)) return {};
            in.dst = decode(args[0], true);
            for (unsigned c = 0; c < (op == Defb ? 1u : 4u); ++c) in.literal[c] = args[1 + c];
            if (op == Def) {
                std::array<float,4> value;
                std::memcpy(value.data(), in.literal.data(), 16);
                p.float_constants.emplace_back(in.dst->reg, value);
            }
        } else {
            if (has_destination(op)) {
                if (k >= length) return {};
                in.dst = decode(args[k++], true);
                if (!relative(*in.dst)) return {};
            }
            if (in.predicated) {
                if (k >= length) return {};
                in.predicate = decode(args[k++], false);
            }
            auto count = source_count(op);
            if (op == SinCos && p.major < 3) count = 3;
            else if (op == SinCos) count = 1;
            if (op == Sgn && p.major < 3) count = 3;
            else if (op == Sgn) count = 1;
            if (op == Tex) {
                if (p.major >= 2) count = 2;
                else if (v == 0x104) count = 1;
                else count = 0;
            }
            if (op == TexCoordOp) count = v == 0x104 ? 1 : 0;
            if (op == TexKill) count = 0;
            if (op == TexDepth) count = 0;
            if (p.major < 2 && op == Mov && length == 1) count = 0;
            in.src.reserve(count);
            while (in.src.size() < count) {
                if (k >= length) return {};
                in.src.push_back(decode(args[k++], false));
                if (!relative(in.src.back())) return {};
            }
            if (k != length && p.major >= 2) return {};
        }
        p.code.push_back(std::move(in));
        i += 1 + length;
    }
    if (!ended) return {};
    p.tokens.assign(tokens.begin(), tokens.begin() + i);
    // vs_1_1 and vs_2_x outputs have fixed registers; record them for linkage.
    return p;
}

namespace {

constexpr const char* prelude = R"(#include <metal_stdlib>
using namespace metal;
struct VertexMisc { int4 i[16]; uint4 b[4]; float4 fixup, fog, point, point_scale; float4 clip[6]; float4 rt; };
struct PixelMisc { int4 i[16]; uint4 b[4]; float4 tfactor, fog_color, fog; float4 stage[8], bump[8], luminance[8]; };
static inline float4 d3d_rcp(float x) { return float4(x == 0 ? INFINITY : 1 / x); }
static inline float4 d3d_rsq(float x) { x = fabs(x); return float4(x == 0 ? INFINITY : rsqrt(x)); }
static inline float4 d3d_log(float x) { x = fabs(x); return float4(x == 0 ? -INFINITY : log2(x)); }
static inline float4 d3d_pow(float x, float y) { return float4(pow(fabs(x), y)); }
static inline float4 d3d_lit(float4 s) {
    float4 r = float4(1, 0, 0, 1);
    r.y = max(s.x, 0.0f);
    float p = clamp(s.w, -128.0f, 128.0f);
    r.z = s.x > 0 ? (s.y > 0 ? pow(s.y, p) : (p == 0 ? 1.0f : 0.0f)) : 0;
    return r;
}
static inline float4 d3d_nrm(float4 s) {
    float d = dot(s.xyz, s.xyz);
    return d == 0 ? float4(0) : s * rsqrt(d);
}
static inline float4 d3d_project(float4 s) { return s.w == 0 ? float4(0) : s / s.w; }
)";

std::string number(float value) {
    if (std::isnan(value)) return "NAN";
    if (std::isinf(value)) return value > 0 ? "INFINITY" : "(-INFINITY)";
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.9g", double(value));
    std::string text = buffer;
    if (text.find_first_of(".eE") == std::string::npos) text += ".0";
    return "(" + text + "f)";
}

std::string component(unsigned c) { return std::string(1, "xyzw"[c & 3]); }

std::string mask_text(unsigned mask) {
    std::string out;
    for (unsigned c = 0; c < 4; ++c) if (mask & (1u << c)) out += "xyzw"[c];
    return out;
}

const char* compare(unsigned code) {
    switch (code) {
    case 1: return ">";
    case 2: return "==";
    case 3: return ">=";
    case 4: return "<";
    case 5: return "!=";
    case 6: return "<=";
    default: return nullptr;
    }
}

std::string semantic_name(unsigned usage, unsigned index) {
    return "e" + std::to_string(usage) + "_" + std::to_string(index);
}

// Canonical varying members. Anything not listed travels as an extra.
std::optional<std::string> canonical(unsigned usage, unsigned index) {
    if (usage == TexCoord && index < 8) return "t" + std::to_string(index);
    if (usage == Color && index < 2) return "c" + std::to_string(index);
    if (usage == Fog && index == 0) return std::string("fog");
    return std::nullopt;
}

std::string varyings(const std::vector<Extra>& extras, unsigned clip_planes, bool point_size, bool flat) {
    std::ostringstream out;
    out << "struct V {\n    float4 position [[position]];\n";
    const char* qualifier = flat ? " [[flat]]" : "";
    for (unsigned i = 0; i < 8; ++i) out << "    float4 t" << i << " [[user(t" << i << ")]];\n";
    out << "    float4 c0 [[user(c0)]]" << qualifier << ";\n    float4 c1 [[user(c1)]]" << qualifier << ";\n";
    out << "    float fog [[user(fog)]];\n    float fogz [[user(fogz)]];\n";
    for (const auto& e : extras)
        out << "    float4 " << semantic_name(e.usage, e.index) << " [[user(" << semantic_name(e.usage, e.index) << ")]];\n";
    if (point_size) out << "    float psize [[point_size]];\n";
    if (clip_planes) out << "    float clip [[clip_distance]] [" << clip_planes << "];\n";
    out << "};\n";
    return std::move(out).str();
}

std::string texture_type(unsigned type) {
    switch (type) {
    case 3: return "texturecube<float>";
    case 4: return "texture3d<float>";
    case ShadowMap: return "depth2d<float>";
    default: return "texture2d<float>";
    }
}

std::string coordinates(unsigned type, const std::string& value) {
    switch (type) {
    case 3: case 4: return "(" + value + ").xyz";
    default: return "(" + value + ").xy";
    }
}

// Reads a bound texture. Depth textures compare the third coordinate, as
// shadow maps do on Direct3D 8 and 9 hardware.
std::string sample_texture(unsigned type, const std::string& stage, const std::string& coord, const std::string& extra = "") {
    if (type == ShadowMap)
        return "float4(s" + stage + ".sample_compare(z" + stage + ", (" + coord + ").xy, saturate((" + coord + ").z)" + extra + "))";
    return "s" + stage + ".sample(z" + stage + ", " + coordinates(type, coord) + extra + ")";
}

// Point sprites replace every texture coordinate.
const char* sprite_coordinates(const PixelLink& link) {
    return link.point_sprite ? "    in.t0 = in.t1 = in.t2 = in.t3 = in.t4 = in.t5 = in.t6 = in.t7 = float4(sprite, 0, 1);\n" : "";
}

// D3DTTFF_PROJECTED. The fixed vertex pipeline moves the divisor to w.
std::string divide(const std::string& coord, bool projected) {
    return projected ? "d3d_project(" + coord + ")" : coord;
}

// The common vertex epilogue: half-pixel alignment, fog depth, clipping, size.
std::string vertex_epilogue(unsigned clip_planes, bool points) {
    std::ostringstream out;
    out << "    out.fogz = M.fog.w != 0 ? out.position.w : (out.position.w != 0 ? out.position.z / out.position.w : out.position.z);\n";
    for (unsigned i = 0; i < clip_planes; ++i)
        out << "    out.clip[" << i << "] = dot(out.position, M.clip[" << i << "]);\n";
    out << "    out.position.xy += M.fixup.xy * out.position.w;\n";
    if (points) out << "    out.psize = clamp(out.psize, M.point.y, M.point.z);\n";
    return std::move(out).str();
}

std::string pixel_epilogue(const PixelLink& link, bool fog) {
    std::ostringstream out;
    if (fog && link.fog_enabled && link.fog) {
        out << "    {\n        float f;\n";
        switch (link.fog) {
        case 1: out << "        f = in.fog;\n"; break;
        case 2: out << "        f = exp(-in.fogz * M.fog.z);\n"; break;
        case 3: out << "        f = exp(-(in.fogz * M.fog.z) * (in.fogz * M.fog.z));\n"; break;
        default: out << "        f = M.fog.y == M.fog.x ? float(in.fogz < M.fog.y) : (M.fog.y - in.fogz) / (M.fog.y - M.fog.x);\n"; break;
        }
        out << "        f = saturate(f);\n        o.c0.rgb = mix(M.fog_color.rgb, o.c0.rgb, f);\n    }\n";
    }
    if (link.alpha_func != 8) {
        if (link.alpha_func == 1) out << "    discard_fragment();\n";
        else {
            const char* op = link.alpha_func == 2 ? "<" : link.alpha_func == 3 ? "==" : link.alpha_func == 4 ? "<=" :
                             link.alpha_func == 5 ? ">" : link.alpha_func == 6 ? "!=" : ">=";
            out << "    if (!(round(saturate(o.c0.a) * 255.0f) " << op << " M.fog.w)) discard_fragment();\n";
        }
    }
    return std::move(out).str();
}

std::string pixel_output(unsigned targets, bool depth) {
    std::ostringstream out;
    out << "struct O {\n";
    for (unsigned i = 0; i < std::max(1u, targets); ++i) out << "    float4 c" << i << " [[color(" << i << ")]];\n";
    if (depth) out << "    float depth [[depth(any)]];\n";
    out << "};\n";
    return std::move(out).str();
}

class Translator {
public:
    Translator(const Program& program) : p(program) {}

    std::string vertex(const VertexLink& link, std::vector<Extra>* extras_out) {
        // Determine the outputs and extras.
        std::vector<Extra> extras;
        bool writes_size = false;
        for (unsigned i = 0; i < 4; ++i) sampler_types[i] = p.samplers[i];
        if (p.major >= 3) {
            for (const auto& d : p.outputs) {
                if (d.usage == Position && d.index == 0) continue;
                if (d.usage == PointSize) { writes_size = true; continue; }
                if (canonical(d.usage, d.index)) continue;
                const Extra e{d.usage, d.index};
                if (std::find(extras.begin(), extras.end(), e) == extras.end()) extras.push_back(e);
            }
        }
        std::ostringstream out;
        out << prelude << varyings(extras, link.clip_planes, link.points, false);
        bool any = false;
        out << "struct VIn {\n";
        for (unsigned i = 0; i < 16; ++i) {
            const auto a = link.inputs[i];
            if (a == Attribute::Absent) continue;
            any = true;
            out << "    " << (a == Attribute::Float ? "float4" : a == Attribute::Int ? "int4" : "uint4")
                << " v" << i << " [[attribute(" << i << ")]];\n";
        }
        if (!any) out << "    float4 unused;\n";
        out << "};\n";
        out << "vertex V tm_vertex(" << (any ? "VIn in [[stage_in]], " : "")
            << "constant float4* C [[buffer(1)]], constant VertexMisc& M [[buffer(2)]]";
        for (unsigned i = 0; i < 4; ++i) {
            if (!p.samplers[i]) continue;
            out << ", " << texture_type(p.samplers[i]) << " s" << i << " [[texture(" << i << ")]], sampler z" << i
                << " [[sampler(" << i << ")]]";
        }
        out << ") {\n    V out = {};\n    float4 v[16] = {};\n";
        for (unsigned i = 0; i < 16; ++i)
            if (link.inputs[i] != Attribute::Absent) out << "    v[" << i << "] = float4(in.v" << i << ");\n";
        out << "    float4 r[32] = {};\n    int4 a0 = 0;\n    int aL = 0;\n    bool4 p0 = false;\n";
        out << "    float4 oPos = float4(0, 0, 0, 1), oFog = 0, oPts = float4(1), oD[2] = {float4(1), float4(0)}, oT[8] = {}, o[12] = {};\n";
        out << body();
        // Copy outputs into varyings.
        if (p.major >= 3) {
            for (const auto& d : p.outputs) {
                const auto reg = "o[" + std::to_string(d.reg) + "]";
                if (d.usage == Position && d.index == 0) out << "    out.position = " << reg << ";\n";
                else if (d.usage == PointSize) {
                    if (link.points) out << "    out.psize = " << reg << ".x;\n";
                } else if (auto name = canonical(d.usage, d.index)) {
                    out << "    out." << *name << (*name == "fog" ? " = " + reg + ".x" : " = " + reg) << ";\n";
                } else out << "    out." << semantic_name(d.usage, d.index) << " = " << reg << ";\n";
            }
            if (link.points && !writes_size) out << "    out.psize = M.point.x;\n";
        } else {
            out << "    out.position = oPos;\n    out.c0 = saturate(oD[0]);\n    out.c1 = saturate(oD[1]);\n";
            for (unsigned i = 0; i < 8; ++i) out << "    out.t" << i << " = oT[" << i << "];\n";
            out << "    out.fog = oFog.x;\n";
            if (link.points) out << "    out.psize = " << (writes_point_size ? "oPts.x" : "M.point.x") << ";\n";
        }
        if (extras_out) *extras_out = std::move(extras);
        out << vertex_epilogue(link.clip_planes, link.points);
        out << "    return out;\n}\n";
        return std::move(out).str();
    }

    std::string pixel(const PixelLink& link) {
        std::ostringstream out;
        const auto v = p.version();
        // Sampler types: declared for ps_2_0+, otherwise from bound textures.
        std::array<std::uint8_t,16> types{};
        for (unsigned i = 0; i < 16; ++i) types[i] = p.major >= 2 ? p.samplers[i] : 0;
        if (p.major < 2) {
            for (const auto& in : p.code) {
                if (in.opcode == Tex && v == 0x104 && in.dst) types[in.dst->reg & 15] = link.textures[in.dst->reg & 15] ? link.textures[in.dst->reg & 15] : 2;
                else if (in.dst && in.dst->type == Texture &&
                         (in.opcode == Tex || in.opcode == TexBem || in.opcode == TexBeml || in.opcode == TexReg2Ar ||
                          in.opcode == TexReg2Gb || in.opcode == TexReg2Rgb || in.opcode == TexM3x2Tex ||
                          in.opcode == TexM3x3Tex || in.opcode == TexM3x3Spec || in.opcode == TexM3x3VSpec ||
                          in.opcode == TexDp3Tex)) {
                    const auto reg = in.dst->reg & 15;
                    types[reg] = link.textures[reg] ? link.textures[reg] : 2;
                }
            }
        }
        for (unsigned i = 0; i < 16; ++i)
            if (types[i] == 2 && link.textures[i] == ShadowMap) types[i] = ShadowMap;
        sampler_types = types;
        projected = link.projected;
        out << prelude << varyings(link.extras, 0, false, link.flat);
        const bool depth_output = writes_depth();
        out << pixel_output(link.targets, depth_output);
        out << "fragment O tm_pixel(V in [[stage_in]], bool front [[front_facing]], "
               "constant float4* C [[buffer(1)]], constant PixelMisc& M [[buffer(2)]]"
            << (link.point_sprite ? ", float2 sprite [[point_coord]]" : "");
        for (unsigned i = 0; i < 16; ++i) {
            if (!types[i]) continue;
            out << ", " << texture_type(types[i]) << " s" << i << " [[texture(" << i << ")]], sampler z" << i
                << " [[sampler(" << i << ")]]";
        }
        out << ") {\n" << sprite_coordinates(link);
        out << "    O o = {};\n    float4 r[32] = {};\n    float4 v[12] = {};\n    float4 t[8] = {};\n";
        out << "    float4 tc[8] = {in.t0, in.t1, in.t2, in.t3, in.t4, in.t5, in.t6, in.t7};\n";
        out << "    int aL = 0;\n    bool4 p0 = false;\n    float4 oC[4] = {};\n    float oDepth = in.position.z;\n";
        out << "    float4 bumpenv = 0;\n";
        if (p.major >= 3) {
            for (const auto& d : p.inputs) {
                std::string value;
                if (auto name = canonical(d.usage, d.index)) value = *name == "fog" ? "float4(in.fog, 0, 0, 0)" : "in." + *name;
                else if (std::find(link.extras.begin(), link.extras.end(), Extra{d.usage, d.index}) != link.extras.end())
                    value = "in." + semantic_name(d.usage, d.index);
                else value = "float4(0)";
                out << "    v[" << d.reg << "] = " << value << ";\n";
            }
        } else {
            out << "    v[0] = in.c0;\n    v[1] = in.c1;\n";
            // ps_1_4 and ps_2_x read texture coordinates through t#.
            if (v >= 0x104) out << "    for (int k = 0; k < 8; ++k) t[k] = tc[k];\n";
        }
        out << body();
        if (p.major < 2) out << "    o.c0 = r[0];\n";
        else {
            for (unsigned i = 0; i < std::max(1u, link.targets); ++i) out << "    o.c" << i << " = oC[" << i << "];\n";
        }
        if (depth_output) out << "    o.depth = oDepth;\n";
        out << pixel_epilogue(link, p.major < 3);
        out << "    return o;\n}\n";
        return std::move(out).str();
    }

private:
    const Program& p;
    std::string code;
    int depth = 1;
    std::map<unsigned, std::size_t> labels;
    std::set<unsigned> int_defs, bool_defs;
    std::array<std::uint8_t,16> sampler_types{};
    std::array<bool,16> projected{};
    bool writes_point_size = false;
    int call_depth = 0;

    bool writes_depth() const {
        return std::any_of(p.code.begin(), p.code.end(), [](const Instruction& in) {
            return (in.dst && in.dst->type == DepthOut) || in.opcode == TexDepth || in.opcode == TexM3x2Depth;
        });
    }

    void line(const std::string& text) {
        code.append(depth * 4, ' ').append(text).push_back('\n');
    }

    const std::string& body() {
        code.reserve(std::min<std::size_t>(p.code.size(), 1024) * 64);
        for (std::size_t i = 0; i < p.code.size(); ++i) {
            const auto& in = p.code[i];
            if (in.opcode == LabelOp) labels[in.src[0].reg] = i;
            if (in.opcode == Defi) {
                int_defs.insert(in.dst->reg);
                std::array<std::int32_t,4> value;
                std::memcpy(value.data(), in.literal.data(), 16);
                line("const int4 i" + std::to_string(in.dst->reg) + " = int4(" + std::to_string(value[0]) + ", " +
                     std::to_string(value[1]) + ", " + std::to_string(value[2]) + ", " + std::to_string(value[3]) + ");");
            }
            if (in.opcode == Defb) {
                bool_defs.insert(in.dst->reg);
                line(std::string("const bool b") + std::to_string(in.dst->reg) + " = " + (in.literal[0] ? "true" : "false") + ";");
            }
            if (in.dst && in.dst->type == RastOut && in.dst->reg == 2) writes_point_size = true;
        }
        emit(0, p.code.size(), true);
        return code;
    }

    void emit(std::size_t first, std::size_t last, bool main) {
        for (std::size_t i = first; i < last; ++i) {
            const auto& in = p.code[i];
            if (in.opcode == LabelOp) {
                if (main) return; // the main program ends at its first label
                continue;
            }
            if (in.opcode == Ret) {
                if (main) {
                    // A ret outside any block ends the main program.
                    if (depth == 1) return;
                }
                continue;
            }
            instruction(in);
        }
    }

    void call(unsigned label) {
        auto it = labels.find(label);
        if (it == labels.end() || call_depth > 8) return;
        ++call_depth;
        std::size_t end = it->second + 1;
        int nest = 0;
        for (; end < p.code.size(); ++end) {
            const auto op = p.code[end].opcode;
            if (op == LabelOp) break;
            if (op == If || op == Ifc || op == LoopOp || op == Rep) ++nest;
            if (op == EndIf || op == EndLoop || op == EndRep) --nest;
            if (op == Ret && nest == 0) break;
        }
        line("{");
        ++depth;
        emit(it->second + 1, end, false);
        --depth;
        line("}");
        --call_depth;
    }

    std::string reg(const Param& r, bool source) {
        const auto n = std::to_string(r.reg);
        auto index = [&](unsigned base) -> std::string {
            if (!r.relative) return std::to_string(base);
            std::string a;
            if (r.rel_type == Loop) a = "aL";
            else a = "a0." + component(r.rel_component);
            return "(" + a + " + " + std::to_string(base) + ")";
        };
        switch (r.type) {
        case Temp: case TempHalf: return "r[" + n + "]";
        case Input:
            if (p.pixel) return "v[" + index(r.reg) + "]";
            return "v[" + index(r.reg) + "]";
        case Const: return r.relative ? "C[clamp(" + index(r.reg) + ", 0, 255)]" : "C[" + n + "]";
        case Const2: return "C[" + std::to_string(r.reg + 2048) + "]";
        case Const3: return "C[" + std::to_string(r.reg + 4096) + "]";
        case Const4: return "C[" + std::to_string(r.reg + 6144) + "]";
        case Addr: // also Texture
            if (p.pixel) {
                return "t[" + n + "]";
            }
            return source ? "float4(a0)" : "a0";
        case RastOut:
            if (r.reg == 0) return "oPos";
            if (r.reg == 1) return "oFog";
            return "oPts";
        case AttrOut: return "oD[" + n + "]";
        case Output:
            if (p.major >= 3) return "o[" + index(r.reg) + "]";
            return "oT[" + n + "]";
        case ConstInt:
            if (int_defs.count(r.reg)) return "float4(i" + n + ")";
            return "float4(M.i[" + n + "])";
        case ColorOut: return "oC[" + n + "]";
        case DepthOut: return "oDepth";
        case ConstBool: return bool_value(r.reg);
        case Loop: return "float4(aL)";
        case Misc:
            if (r.reg == 0) return "float4(floor(in.position.xy), 0, 0)";
            return "float4(front ? 1.0f : -1.0f)";
        case Predicate: return "float4(p0)";
        default: throw std::runtime_error("unsupported D3D9 register type " + std::to_string(r.type));
        }
    }

    std::string bool_value(unsigned reg) {
        if (bool_defs.count(reg)) return "b" + std::to_string(reg);
        return "(M.b[" + std::to_string(reg / 4) + "][" + std::to_string(reg % 4) + "] != 0)";
    }

    std::string int_value(unsigned reg) {
        if (int_defs.count(reg)) return "i" + std::to_string(reg);
        return "M.i[" + std::to_string(reg) + "]";
    }

    std::string swizzle(unsigned s) {
        std::string out = ".";
        for (unsigned c = 0; c < 4; ++c) out += "xyzw"[(s >> (2 * c)) & 3];
        return out == ".xyzw" ? "" : out;
    }

    std::string source(const Param& r, unsigned offset = 0) {
        Param q = r;
        q.reg += offset;
        auto base = reg(q, true);
        if (q.type == Const && p.pixel && p.major < 2) base = "clamp(" + base + ", -1.0f, 1.0f)";
        auto value = "(" + base + ")" + swizzle(r.swizzle);
        switch (r.modifier) {
        case 0: return value;
        case 1: return "(-" + value + ")";
        case 2: return "(" + value + " - 0.5f)";
        case 3: return "(0.5f - " + value + ")";
        case 4: return "(2.0f * " + value + " - 1.0f)";
        case 5: return "(1.0f - 2.0f * " + value + ")";
        case 6: return "(1.0f - " + value + ")";
        case 7: return "(2.0f * " + value + ")";
        case 8: return "(-2.0f * " + value + ")";
        case 9: return "(" + value + " / " + value + ".z)";
        case 10: return "(" + value + " / " + value + ".w)";
        case 11: return "fabs(" + value + ")";
        case 12: return "(-fabs(" + value + "))";
        case 13: return "float4(!bool4(" + value + "))";
        default: throw std::runtime_error("unsupported D3D9 source modifier");
        }
    }

    std::string scalar(const Param& r) {
        // Replicate-swizzled scalar operand; an unswizzled one reads w.
        return "(" + source(r) + ").w";
    }

    void store(const Instruction& in, const std::string& value) {
        const auto& d = *in.dst;
        auto target = reg(d, false);
        std::string v = "(" + value + ")";
        if (d.shift) {
            const float factor = d.shift > 0 ? float(1 << d.shift) : 1.0f / float(1 << -d.shift);
            v = "(" + v + " * " + number(factor) + ")";
        }
        if (d.modifier & 1) v = "saturate(" + v + ")";
        if (p.pixel && p.major < 2 && d.type == Temp) v = "clamp(" + v + ", -8.0f, 8.0f)";
        auto mask = d.mask ? d.mask : 0xfu;
        if (d.type == Addr && !p.pixel) {
            // a0 holds integers; vs_1_1 mov rounds toward negative infinity.
            const auto round = (in.opcode == Mova && p.major >= 2) ? "int4(rint(" : "int4(floor(";
            v = std::string(round) + v + "))";
        }
        if (d.type == DepthOut || (d.type == RastOut && d.reg != 0)) {
            line(target + " = float4(" + v + ").x" + (d.type == DepthOut ? ";" : " * float4(1);"));
            return;
        }
        if (d.type == Predicate) {
            line("p0." + mask_text(mask) + " = bool4(" + v + ")." + mask_text(mask) + ";");
            return;
        }
        if (in.predicated) {
            for (unsigned c = 0; c < 4; ++c) {
                if (!(mask & (1u << c))) continue;
                const auto pc = component((in.predicate.swizzle >> (2 * c)) & 3);
                const auto cond = std::string(in.predicate.modifier == 13 ? "!" : "") + "p0." + pc;
                line("if (" + cond + ") " + target + "." + component(c) + " = " + v + "." + component(c) + ";");
            }
            return;
        }
        const auto m = mask_text(mask);
        if (m == "xyzw") line(target + " = " + v + ";");
        else line(target + "." + m + " = " + v + "." + m + ";");
    }

    std::string sample(unsigned stage, const std::string& coord, const std::string& extra = "") {
        const auto type = sampler_types[stage & 15] ? sampler_types[stage & 15] : 2;
        return sample_texture(type, std::to_string(stage), coord, extra);
    }

    void instruction(const Instruction& in) {
        auto s = [&](unsigned k) { return source(in.src.at(k)); };
        const auto v = p.version();
        switch (in.opcode) {
        case Nop: case Dcl: case Def: case Defi: case Defb: case Phase: return;
        case Mov: case Mova: store(in, s(0)); return;
        case Add: store(in, s(0) + " + " + s(1)); return;
        case Sub: store(in, s(0) + " - " + s(1)); return;
        case Mul: store(in, s(0) + " * " + s(1)); return;
        case Mad: store(in, s(0) + " * " + s(1) + " + " + s(2)); return;
        case Rcp: store(in, "d3d_rcp(" + scalar(in.src[0]) + ")"); return;
        case Rsq: store(in, "d3d_rsq(" + scalar(in.src[0]) + ")"); return;
        case Dp3: store(in, "float4(dot((" + s(0) + ").xyz, (" + s(1) + ").xyz))"); return;
        case Dp4: store(in, "float4(dot(" + s(0) + ", " + s(1) + "))"); return;
        case Dp2Add: store(in, "float4(dot((" + s(0) + ").xy, (" + s(1) + ").xy) + " + scalar(in.src[2]) + ")"); return;
        case Min: store(in, "min(" + s(0) + ", " + s(1) + ")"); return;
        case Max: store(in, "max(" + s(0) + ", " + s(1) + ")"); return;
        case Slt: store(in, "float4(" + s(0) + " < " + s(1) + ")"); return;
        case Sge: store(in, "float4(" + s(0) + " >= " + s(1) + ")"); return;
        case Exp: store(in, "float4(exp2(" + scalar(in.src[0]) + "))"); return;
        case ExpP:
            if (p.major < 2) {
                const auto x = scalar(in.src[0]);
                store(in, "float4(exp2(floor(" + x + ")), " + x + " - floor(" + x + "), exp2(" + x + "), 1)");
            } else store(in, "float4(exp2(" + scalar(in.src[0]) + "))");
            return;
        case Log: case LogP: store(in, "d3d_log(" + scalar(in.src[0]) + ")"); return;
        case Lit: store(in, "d3d_lit(" + s(0) + ")"); return;
        case Dst: {
            const auto a = s(0), b = s(1);
            store(in, "float4(1, (" + a + ").y * (" + b + ").y, (" + a + ").z, (" + b + ").w)");
            return;
        }
        case Lrp: store(in, "mix(" + s(2) + ", " + s(1) + ", " + s(0) + ")"); return;
        case Frc: store(in, "fract(" + s(0) + ")"); return;
        case Pow: store(in, "d3d_pow(" + scalar(in.src[0]) + ", " + scalar(in.src[1]) + ")"); return;
        case Crs: store(in, "float4(cross((" + s(0) + ").xyz, (" + s(1) + ").xyz), 0)"); return;
        case Sgn: store(in, "sign(" + s(0) + ")"); return;
        case Abs: store(in, "fabs(" + s(0) + ")"); return;
        case Nrm: store(in, "d3d_nrm(" + s(0) + ")"); return;
        case SinCos: {
            const auto x = scalar(in.src[0]);
            store(in, "float4(cos(" + x + "), sin(" + x + "), 0, 0)");
            return;
        }
        case M4x4: case M4x3: case M3x4: case M3x3: case M3x2: {
            const unsigned rows = in.opcode == M4x4 || in.opcode == M3x4 ? 4 : in.opcode == M3x2 ? 2 : 3;
            const bool four = in.opcode == M4x4 || in.opcode == M4x3;
            const auto a = s(0);
            std::string value = "float4(";
            for (unsigned k = 0; k < 4; ++k) {
                if (k) value += ", ";
                if (k >= rows) { value += "0"; continue; }
                const auto row = source(in.src[1], k);
                value += four ? "dot(" + a + ", " + row + ")" : "dot((" + a + ").xyz, (" + row + ").xyz)";
            }
            value += ")";
            Instruction copy = in;
            copy.dst->mask &= (1u << rows) - 1;
            store(copy, value);
            return;
        }
        case Cmp: store(in, "select(" + s(2) + ", " + s(1) + ", " + s(0) + " >= 0)"); return;
        case Cnd:
            // Paired with an alpha instruction, the comparison always holds.
            if (in.coissue && v < 0x104) store(in, s(1));
            else if (v < 0x104) store(in, "((" + s(0) + ").w > 0.5f ? " + s(1) + " : " + s(2) + ")");
            else store(in, "select(" + s(2) + ", " + s(1) + ", " + s(0) + " > 0.5f)");
            return;
        case Dsx: store(in, "dfdx(" + s(0) + ")"); return;
        case Dsy: store(in, "dfdy(" + s(0) + ")"); return;
        case Setp: {
            const auto op = compare(in.controls & 7);
            if (!op) throw std::runtime_error("invalid D3D9 comparison");
            store(in, "float4(" + s(0) + " " + op + " " + s(1) + ")");
            return;
        }
        case If: line("if (" + bool_source(in.src[0]) + ") {"); ++depth; return;
        case Ifc: {
            const auto op = compare(in.controls & 7);
            if (!op) throw std::runtime_error("invalid D3D9 comparison");
            line("if (" + scalar(in.src[0]) + " " + op + " " + scalar(in.src[1]) + ") {");
            ++depth;
            return;
        }
        case Else: --depth; line("} else {"); ++depth; return;
        case EndIf: case EndLoop: case EndRep:
            if (in.opcode == EndLoop) line("aL += loop_step" + std::to_string(depth - 1) + ";");
            --depth;
            line("}");
            if (in.opcode == EndLoop) {
                line("aL = saved_aL" + std::to_string(depth - 1) + ";");
                --depth;
                line("}");
            }
            return;
        case Rep: {
            const auto n = std::to_string(depth);
            line("for (int rep" + n + " = 0; rep" + n + " < min(" + int_value(in.src[0].reg) + ".x, 255); ++rep" + n + ") {");
            ++depth;
            return;
        }
        case LoopOp: {
            const auto n = std::to_string(depth);
            const auto i = int_value(in.src[1].reg);
            line("{");
            ++depth;
            line("const int saved_aL" + n + " = aL;");
            line("aL = " + i + ".y;");
            line("const int loop_step" + std::to_string(depth) + " = " + i + ".z;");
            line("for (int loop" + n + " = 0; loop" + n + " < min(" + i + ".x, 255); ++loop" + n + ") {");
            ++depth;
            return;
        }
        case Break: line("break;"); return;
        case Breakc: {
            const auto op = compare(in.controls & 7);
            if (!op) throw std::runtime_error("invalid D3D9 comparison");
            line("if (" + scalar(in.src[0]) + " " + op + " " + scalar(in.src[1]) + ") break;");
            return;
        }
        case BreakP: line("if (" + predicate_source(in.src[0]) + ") break;"); return;
        case Call: call(in.src[0].reg); return;
        case CallNz: {
            const auto& c = in.src[1];
            const auto cond = c.type == Predicate ? predicate_source(c) : bool_source(c);
            line("if (" + cond + ")");
            call(in.src[0].reg);
            return;
        }
        case TexKill: {
            const auto& d = *in.dst;
            auto value = p.major < 2 && d.type == Texture && v < 0x104 ? "tc[" + std::to_string(d.reg) + "]" : reg(d, true);
            const auto mask = p.major < 2 ? 7u : (d.mask ? d.mask : 0xfu);
            line("if (any((" + value + ")." + mask_text(mask) + " < 0)) discard_fragment();");
            return;
        }
        case TexCoordOp:
            if (v == 0x104) store(in, s(0));
            else store(in, "float4(saturate(tc[" + std::to_string(in.dst->reg) + "].xyz), 1)");
            return;
        case Tex: {
            if (p.major >= 2) {
                const auto stage = in.src[1].reg;
                const auto coord = s(0);
                const auto c = std::to_string(stage);
                const auto type = sampler_types[stage & 15] ? sampler_types[stage & 15] : 2;
                std::string value;
                if (in.controls == 1) {
                    value = sample(stage, "(" + coord + ") / (" + coord + ").w");
                } else if (in.controls == 2) {
                    value = sample(stage, coord, ", bias((" + coord + ").w)");
                } else value = sample(stage, coord);
                (void)type;
                store(in, value + swizzle(in.src[1].swizzle));
                return;
            }
            if (v == 0x104) {
                store(in, sample(in.dst->reg, s(0)));
                return;
            }
            const auto n = std::to_string(in.dst->reg);
            store(in, sample(in.dst->reg, project(in.dst->reg, "tc[" + n + "]")));
            return;
        }
        case TexLdl: {
            const auto stage = in.src[1].reg;
            const auto coord = s(0);
            store(in, sample(stage, coord, ", level((" + coord + ").w)") + swizzle(in.src[1].swizzle));
            return;
        }
        case TexLdd: {
            const auto stage = in.src[1].reg;
            const auto type = sampler_types[stage & 15] ? sampler_types[stage & 15] : 2;
            std::string grad = type == 3 ? "gradientcube" : type == 4 ? "gradient3d" : "gradient2d";
            const auto dx = coordinates(type, s(2)), dy = coordinates(type, s(3));
            store(in, sample(stage, s(0), ", " + grad + "(" + dx + ", " + dy + ")") + swizzle(in.src[1].swizzle));
            return;
        }
        case TexBem: case TexBeml: {
            const auto m = in.dst->reg, n = in.src[0].reg;
            const auto ms = std::to_string(m), ns = std::to_string(n);
            line("{");
            ++depth;
            line("float2 c = tc[" + ms + "].xy + M.bump[" + ms + "].xy * t[" + ns + "].x + M.bump[" + ms + "].zw * t[" + ns + "].y;");
            Instruction copy = in;
            std::string value = sample(m, "float4(c, 0, 0)");
            if (in.opcode == TexBeml)
                value = "(" + value + " * saturate(t[" + ns + "].z * M.luminance[" + ms + "].x + M.luminance[" + ms + "].y))";
            store(copy, value);
            --depth;
            line("}");
            return;
        }
        case TexReg2Ar: store(in, sample(in.dst->reg, "float4(" + s(0) + ".w, " + s(0) + ".x, 0, 0)")); return;
        case TexReg2Gb: store(in, sample(in.dst->reg, "float4(" + s(0) + ".y, " + s(0) + ".z, 0, 0)")); return;
        case TexReg2Rgb: store(in, sample(in.dst->reg, s(0))); return;
        case TexM3x2Pad: case TexM3x3Pad: {
            const auto n = std::to_string(in.dst->reg);
            line("t[" + n + "].x = dot(tc[" + n + "].xyz, (" + s(0) + ").xyz);");
            return;
        }
        case TexM3x2Tex: case TexM3x2Depth: case TexM3x3Tex: case TexM3x3: case TexM3x3Spec: case TexM3x3VSpec: {
            const auto m = in.dst->reg;
            const bool three = in.opcode != TexM3x2Tex && in.opcode != TexM3x2Depth;
            const auto ms = std::to_string(m), src = s(0);
            std::string u = "t[" + std::to_string(m - (three ? 2 : 1)) + "].x";
            std::string w = three ? "t[" + std::to_string(m - 1) + "].x" : "0";
            std::string z = "dot(tc[" + ms + "].xyz, (" + src + ").xyz)";
            std::string vec = three ? "float3(" + u + ", " + w + ", " + z + ")" : "float3(" + u + ", " + z + ", 0)";
            if (in.opcode == TexM3x2Depth) {
                line("oDepth = (" + z + ") == 0 ? 1.0f : " + u + " / (" + z + ");");
                return;
            }
            if (in.opcode == TexM3x3) { store(in, "float4(" + vec + ", 1)"); return; }
            if (in.opcode == TexM3x3Spec || in.opcode == TexM3x3VSpec) {
                std::string eye = in.opcode == TexM3x3Spec ? "(" + s(1) + ").xyz"
                    : "float3(tc[" + std::to_string(m - 2) + "].w, tc[" + std::to_string(m - 1) + "].w, tc[" + ms + "].w)";
                line("{");
                ++depth;
                line("float3 N = " + vec + ";");
                line("float3 E = " + eye + ";");
                line("float3 R = 2 * N * dot(N, E) / max(dot(N, N), 1e-20f) - E;");
                store(in, sample(m, "float4(R, 0)"));
                --depth;
                line("}");
                return;
            }
            store(in, sample(m, "float4(" + vec + ", 0)"));
            return;
        }
        case TexDp3Tex: {
            const auto ms = std::to_string(in.dst->reg);
            store(in, sample(in.dst->reg, "float4(dot(tc[" + ms + "].xyz, (" + s(0) + ").xyz), 0, 0, 0)"));
            return;
        }
        case TexDp3: {
            const auto ms = std::to_string(in.dst->reg);
            store(in, "float4(dot(tc[" + ms + "].xyz, (" + s(0) + ").xyz))");
            return;
        }
        case TexDepth: {
            const auto r = std::to_string(in.dst->reg);
            line("oDepth = r[" + r + "].y == 0 ? 1.0f : saturate(r[" + r + "].x / r[" + r + "].y);");
            return;
        }
        case Bem: {
            const auto d = std::to_string(in.dst->reg);
            store(in, "float4((" + s(0) + ").x + M.bump[" + d + "].x * (" + s(1) + ").x + M.bump[" + d + "].z * (" + s(1) +
                      ").y, (" + s(0) + ").y + M.bump[" + d + "].y * (" + s(1) + ").x + M.bump[" + d + "].w * (" + s(1) + ").y, 0, 0)");
            return;
        }
        default:
            throw std::runtime_error("unsupported D3D9 shader opcode " + std::to_string(in.opcode));
        }
    }

    std::string project(unsigned stage, const std::string& coord) { return divide(coord, projected[stage & 15]); }

    std::string bool_source(const Param& r) {
        std::string value = r.type == ConstBool ? bool_value(r.reg) : "bool(" + source(r) + ".x)";
        return r.modifier == 13 ? "!" + value : value;
    }

    std::string predicate_source(const Param& r) {
        std::string value = "p0." + component(r.swizzle & 3);
        return r.modifier == 13 ? "!" + value : value;
    }

};

} // namespace

std::string vertex_msl(const Program& program, const VertexLink& link, std::vector<Extra>* extras) {
    Translator t(program);
    return t.vertex(link, extras);
}

std::string pixel_msl(const Program& program, const PixelLink& link) {
    Translator t(program);
    return t.pixel(link);
}

namespace {

constexpr const char* fixed_uniforms = R"(struct Light { float4 diffuse, specular, ambient, position, direction, range, attenuation; };
struct Fixed {
    float4x4 world_view_projection, world_view, normal, projection;
    float4x4 texture[8];
    float4x4 blend[4];
    float4 material_diffuse, material_ambient, material_specular, material_emissive;
    float4 ambient, power;
    Light lights[8];
};
)";

// Fixed attribute registers for generated vertex code.
enum FixedInput : unsigned { InPosition = 0, InWeights = 1, InIndices = 2, InNormal = 3, InSize = 4,
                             InDiffuse = 5, InSpecular = 6, InTexture = 7 };

std::string expand(const std::string& value, unsigned size) {
    switch (size) {
    case 1: return "float4(" + value + ".x, 1, 0, 0)";
    case 2: return "float4(" + value + ".xy, 1, 0)";
    case 3: return "float4(" + value + ".xyz, 1)";
    default: return value;
    }
}

} // namespace

std::string fixed_vertex_msl(const FixedVertex& f, const VertexLink& link) {
    std::ostringstream out;
    out << prelude << fixed_uniforms << varyings({}, link.clip_planes, link.points, false);
    bool any = false;
    out << "struct VIn {\n";
    for (unsigned i = 0; i < 16; ++i) {
        const auto a = link.inputs[i];
        if (a == Attribute::Absent) continue;
        any = true;
        out << "    " << (a == Attribute::Float ? "float4" : a == Attribute::Int ? "int4" : "uint4")
            << " v" << i << " [[attribute(" << i << ")]];\n";
    }
    if (!any) out << "    float4 unused;\n";
    out << "};\n";
    out << "vertex V tm_vertex(" << (any ? "VIn in [[stage_in]], " : "")
        << "constant Fixed& F [[buffer(1)]], constant VertexMisc& M [[buffer(2)]]) {\n";
    out << "    V out = {};\n";
    auto input = [&](unsigned i, const std::string& fallback) {
        return link.inputs[i] != Attribute::Absent ? "float4(in.v" + std::to_string(i) + ")" : fallback;
    };
    out << "    float4 position = " << input(InPosition, "float4(0, 0, 0, 1)") << ";\n";
    out << "    float4 diffuse = " << input(InDiffuse, "float4(1)") << ";\n";
    out << "    float4 specular = " << input(InSpecular, "float4(0)") << ";\n";
    out << "    float3 N = " << (f.normal ? input(InNormal, "float4(0)") + ".xyz" : "float3(0)") << ";\n";
    out << "    float4 eye = float4(0, 0, 0, 1);\n";
    if (f.rhw) {
        out << "    {\n        float w = position.w == 0 ? 1.0f : 1.0f / position.w;\n";
        out << "        float2 ndc = float2((position.x - M.rt.x) / M.rt.z * 2 - 1, 1 - (position.y - M.rt.y) / M.rt.w * 2);\n";
        out << "        out.position = float4(ndc * w, position.z * w, w);\n    }\n";
    } else if (f.blend_weights) {
        out << "    {\n        float4 weights = " << input(InWeights, "float4(0)") << ";\n        float rest = 1;\n";
        out << "        float3 n = 0;\n";
        for (unsigned k = 0; k <= f.blend_weights; ++k) {
            const auto w = k < f.blend_weights ? "weights[" + std::to_string(k) + "]" : std::string("rest");
            out << "        eye += " << w << " * (F.blend[" << k << "] * position);\n";
            out << "        n += " << w << " * (F.blend[" << k << "] * float4(N, 0)).xyz;\n";
            if (k < f.blend_weights) out << "        rest -= " << w << ";\n";
        }
        out << "        eye -= float4(0, 0, 0, 1);\n        N = n;\n";
        out << "        out.position = F.projection * eye;\n    }\n";
    } else {
        out << "    eye = F.world_view * position;\n";
        out << "    out.position = F.world_view_projection * position;\n";
        out << "    N = (F.normal * float4(N, 0)).xyz;\n";
    }
    if (f.normalize) out << "    if (dot(N, N) > 0) N = normalize(N);\n";
    out << "    float3 P = eye.xyz / (eye.w == 0 ? 1.0f : eye.w);\n";
    // Lighting.
    if (f.lighting && !f.rhw) {
        auto source = [&](unsigned choice, const char* material) -> std::string {
            if (f.color_vertex) {
                if (choice == 1 && f.diffuse) return "diffuse";
                if (choice == 2 && f.specular) return "specular";
            }
            return std::string("F.") + material;
        };
        out << "    {\n";
        out << "        float4 cd = " << source(f.diffuse_source, "material_diffuse") << ";\n";
        out << "        float4 ca = " << source(f.ambient_source, "material_ambient") << ";\n";
        out << "        float4 cs = " << source(f.specular_source, "material_specular") << ";\n";
        out << "        float4 ce = " << source(f.emissive_source, "material_emissive") << ";\n";
        out << "        float3 amb = 0, dif = 0, spe = 0;\n";
        for (unsigned k = 0; k < 8; ++k) {
            const auto type = f.lights[k];
            if (!type) continue;
            const auto L = "F.lights[" + std::to_string(k) + "]";
            out << "        {\n            float3 dir;\n            float att = 1;\n";
            if (type == 3) out << "            dir = normalize(-" << L << ".direction.xyz);\n";
            else {
                out << "            float3 d = " << L << ".position.xyz - P;\n            float dist = length(d);\n";
                out << "            dir = dist > 0 ? d / dist : float3(0);\n";
                out << "            att = dist > " << L << ".range.x ? 0.0f : 1.0f / max(" << L << ".attenuation.x + "
                    << L << ".attenuation.y * dist + " << L << ".attenuation.z * dist * dist, 1e-20f);\n";
                if (type == 2) {
                    out << "            float rho = dot(normalize(-" << L << ".direction.xyz), dir);\n";
                    out << "            att *= rho > " << L << ".range.z ? 1.0f : rho <= " << L << ".range.w ? 0.0f : pow((rho - "
                        << L << ".range.w) / max(" << L << ".range.z - " << L << ".range.w, 1e-20f), " << L << ".range.y);\n";
                }
            }
            out << "            amb += " << L << ".ambient.rgb * att;\n";
            out << "            float ndl = dot(N, dir);\n";
            out << "            if (ndl > 0) {\n";
            out << "                dif += " << L << ".diffuse.rgb * ndl * att;\n";
            out << "                float3 H = normalize(" << (f.local_viewer ? "normalize(-P)" : "float3(0, 0, -1)") << " + dir);\n";
            out << "                float nh = max(dot(N, H), 0.0f);\n";
            out << "                if (F.power.x > 0) spe += " << L << ".specular.rgb * pow(nh, F.power.x) * att;\n";
            out << "                else spe += " << L << ".specular.rgb * att;\n";
            out << "            }\n        }\n";
        }
        out << "        out.c0 = saturate(float4(ce.rgb + ca.rgb * (F.ambient.rgb + amb) + cd.rgb * dif, cd.a));\n";
        // Without D3DRS_SPECULARENABLE the vertex color passes through.
        out << "        out.c1 = saturate(" << (f.highlights ? "float4(cs.rgb * spe, cs.a)" : "specular") << ");\n    }\n";
    } else {
        out << "    out.c0 = saturate(diffuse);\n    out.c1 = saturate(specular);\n";
    }
    // Texture coordinates.
    for (unsigned s = 0; s < 8; ++s) {
        const auto index = f.texcoord_index[s] & 7, generation = f.texcoord_index[s] >> 16;
        std::string value;
        unsigned size = 4;
        switch (generation) {
        case 1: value = "float4(N, 1)"; size = 3; break;
        case 2: value = "float4(P, 1)"; size = 3; break;
        case 3:
            size = 3;
            value = std::string("float4(reflect(") + (f.local_viewer ? "normalize(P)" : "float3(0, 0, 1)") +
                    ", N), 1)";
            break;
        case 4:
            value = std::string("float4(reflect(") + (f.local_viewer ? "normalize(P)" : "float3(0, 0, 1)") +
                    ", N).xy * 0.5f + 0.5f, 0, 1)";
            break;
        default:
            if (f.texcoords & (1u << index)) {
                value = "float4(in.v" + std::to_string(InTexture + index) + ")";
                size = f.texcoord_size[index];
            } else value = "float4(0, 0, 0, 1)";
            break;
        }
        if (!f.rhw) {
            // Counts other than 2 to 4 leave the coordinates alone. Unused
            // components are zero.
            const bool projected = f.texture_flags[s] & 256;
            if (const auto count = f.texture_flags[s] & ~256u; count >= 2 && count <= 4) {
                value = "(F.texture[" + std::to_string(s) + "] * " + expand(value, size) + ")";
                size = count;
            }
            if (size < 4) {
                const std::string t = "t" + std::to_string(s);
                out << "    float4 " << t << " = " << value << ";\n";
                value = "float4(" + t + ".x, " + (size > 1 ? t + ".y" : "0") + ", " + (size > 2 ? t + ".z" : "0") + ", " +
                        (projected ? t + "[" + std::to_string(size - 1) + "]" : "0") + ")";
            }
        }
        out << "    out.t" << s << " = " << value << ";\n";
    }
    // Vertex fog.
    if (f.vertex_fog && !f.rhw) {
        out << "    {\n        float d = " << (f.range_fog ? "length(P)" : "fabs(P.z)") << ";\n";
        if (f.vertex_fog == 3) out << "        out.fog = M.fog.y == M.fog.x ? 0.0f : (M.fog.y - d) / (M.fog.y - M.fog.x);\n";
        else if (f.vertex_fog == 1) out << "        out.fog = exp(-d * M.fog.z);\n";
        else out << "        out.fog = exp(-(d * M.fog.z) * (d * M.fog.z));\n";
        out << "        out.fog = saturate(out.fog);\n    }\n";
    } else out << "    out.fog = specular.a;\n";
    if (link.points) {
        out << "    out.psize = " << (f.point_size ? input(InSize, "float4(1)") + ".x" : "M.point.x") << ";\n";
        out << "    if (M.point.w != 0) {\n        float de = length(P);\n";
        out << "        out.psize = M.point_scale.w * out.psize * sqrt(1.0f / max(M.point_scale.x + M.point_scale.y * de + M.point_scale.z * de * de, 1e-20f));\n    }\n";
    }
    out << vertex_epilogue(link.clip_planes, link.points);
    out << "    return out;\n}\n";
    return std::move(out).str();
}

std::string fixed_pixel_msl(const FixedPixel& f, const PixelLink& link) {
    std::ostringstream out;
    out << prelude << varyings({}, 0, false, link.flat) << pixel_output(link.targets, false);
    out << "fragment O tm_pixel(V in [[stage_in]], constant PixelMisc& M [[buffer(2)]]"
        << (link.point_sprite ? ", float2 sprite [[point_coord]]" : "");
    unsigned active = 0;
    while (active < 8 && f.stages[active].color_op > 1) ++active;
    auto uses_texture = [&](const FixedStage& s) {
        auto arg = [](std::uint8_t a) { return (a & 0xf) == 2; };
        const bool color = s.color_op > 1 && (arg(s.color_args[0]) || arg(s.color_args[1]) || arg(s.color_args[2]) ||
                                               s.color_op == 13 || s.color_op == 15 || s.color_op == 22 || s.color_op == 23);
        const bool alpha = s.color_op > 1 && s.alpha_op > 1 &&
                           (arg(s.alpha_args[0]) || arg(s.alpha_args[1]) || arg(s.alpha_args[2]) ||
                            s.alpha_op == 13 || s.alpha_op == 15);
        return color || alpha;
    };
    for (unsigned s = 0; s < active; ++s) {
        if (!uses_texture(f.stages[s]) || !f.stages[s].texture) continue;
        out << ", " << texture_type(f.stages[s].texture) << " s" << s << " [[texture(" << s << ")]], sampler z" << s
            << " [[sampler(" << s << ")]]";
    }
    out << ") {\n" << sprite_coordinates(link) << "    O o = {};\n    float4 diffuse = in.c0, specular = in.c1, current = in.c0, temp = 0;\n    float bump_luminance = 1;\n";
    out << "    float4 tc[8] = {in.t0, in.t1, in.t2, in.t3, in.t4, in.t5, in.t6, in.t7};\n";
    bool dimmed = false;               // the stage before scales this one's texture
    for (unsigned s = 0; s < active; ++s) {
        auto st = f.stages[s];
        const auto n = std::to_string(s);
        if (!st.texture) {
            // Without a texture, selecting it selects the other argument.
            auto unselect = [](std::uint8_t& op, const std::uint8_t* args) {
                if (op == 2 && (args[1] & 15) == 2) op = 3;
                else if (op == 3 && (args[2] & 15) == 2) op = 2;
            };
            unselect(st.color_op, st.color_args);
            unselect(st.alpha_op, st.alpha_args);
        }
        out << "    {\n        float4 tex = float4(1);\n";
        if (uses_texture(st) && st.texture) {
            out << "        tex = " << sample_texture(st.texture, n, divide("tc[" + n + "]", st.projected)) << ";\n";
            if (dimmed) out << "        tex.rgb *= bump_luminance;\n";
        }
        dimmed = false;
        auto arg = [&](std::uint8_t a, bool alpha) {
            std::string v;
            switch (a & 0xf) {
            case 0: v = "diffuse"; break;
            case 1: v = "current"; break;
            case 2: v = "tex"; break;
            case 3: v = "M.tfactor"; break;
            case 4: v = "specular"; break;
            case 5: v = "temp"; break;
            case 6: v = "M.stage[" + n + "]"; break;
            default: v = "current"; break;
            }
            if (a & 0x20 && !alpha) v = v + ".aaaa";
            if (a & 0x10) v = "(1.0f - " + v + ")";
            return v;
        };
        auto op = [&](std::uint8_t code, const std::uint8_t* args, bool alpha) -> std::string {
            const auto a1 = arg(args[1], alpha), a2 = arg(args[2], alpha), a0 = arg(args[0], alpha);
            switch (code) {
            case 2: return a1;
            case 3: return a2;
            case 4: return a1 + " * " + a2;
            case 5: return "2 * " + a1 + " * " + a2;
            case 6: return "4 * " + a1 + " * " + a2;
            case 7: return a1 + " + " + a2;
            case 8: return a1 + " + " + a2 + " - 0.5f";
            case 9: return "2 * (" + a1 + " + " + a2 + " - 0.5f)";
            case 10: return a1 + " - " + a2;
            case 11: return a1 + " + " + a2 + " - " + a1 + " * " + a2;
            case 12: return "mix(" + a2 + ", " + a1 + ", diffuse.a)";
            case 13: return "mix(" + a2 + ", " + a1 + ", tex.a)";
            case 14: return "mix(" + a2 + ", " + a1 + ", M.tfactor.a)";
            case 15: return a1 + " + " + a2 + " * (1 - tex.a)";
            case 16: return "mix(" + a2 + ", " + a1 + ", current.a)";
            case 18: return alpha ? a1 : "float4((" + a1 + ").rgb + (" + a1 + ").a * (" + a2 + ").rgb, 0)";
            case 19: return alpha ? a1 : "float4((" + a1 + ").rgb * (" + a2 + ").rgb + (" + a1 + ").a, 0)";
            case 20: return alpha ? a1 : "float4((1 - (" + a1 + ").a) * (" + a2 + ").rgb + (" + a1 + ").rgb, 0)";
            case 21: return alpha ? a1 : "float4((1 - (" + a1 + ").rgb) * (" + a2 + ").rgb + (" + a1 + ").a, 0)";
            case 24: return "float4(dot((" + a1 + ").rgb - 0.5f, (" + a2 + ").rgb - 0.5f) * 4)";
            case 25: return a0 + " + " + a1 + " * " + a2;
            case 26: return "mix(" + a2 + ", " + a1 + ", " + a0 + ")";
            default: return "current";
            }
        };
        if (st.color_op == 22 || st.color_op == 23) {
            // Perturb the next stage's coordinates by this stage's (du, dv).
            if (s + 1 < 8) {
                const auto next = std::to_string(s + 1);
                out << "        tc[" << next << "].xy += M.bump[" << n << "].xy * tex.x + M.bump[" << n << "].zw * tex.y;\n";
            }
            if (st.color_op == 23) {
                out << "        bump_luminance = saturate(tex.z * M.luminance[" << n << "].x + M.luminance[" << n << "].y);\n";
                dimmed = true;
            }
            out << "    }\n";
            continue;
        }
        out << "        float4 color = saturate(float4(" << op(st.color_op, st.color_args, false) << "));\n";
        const bool dot3 = st.color_op == 24;
        out << "        float alpha = " << (dot3 ? std::string("color.a")
                                         : st.alpha_op > 1 ? "saturate(float4(" + op(st.alpha_op, st.alpha_args, true) + ")).a"
                                                           : std::string("current.a")) << ";\n";
        out << "        " << (st.result == 5 ? "temp" : "current") << " = float4(color.rgb, alpha);\n    }\n";
    }
    if (f.specular) out << "    current.rgb = saturate(current.rgb + specular.rgb);\n";
    out << "    o.c0 = current;\n";
    out << pixel_epilogue(link, true);
    out << "    return o;\n}\n";
    return std::move(out).str();
}

} // namespace transmute::win64::d3d9
