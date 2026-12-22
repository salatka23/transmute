#include "win64/media/vfw.hpp"

#include "win64/media/dialog.hpp"
#include "win64/media/video_codec.hpp"

#include <algorithm>
#include <cctype>

// The Installable Compression Manager of msvfw32.
namespace transmute::win64::media {
namespace vfw {
namespace {

struct Info { // ICINFO
    Dword size, type, handler, flags, version, manager;
    char16_t name[16], description[128], driver[128];
};
struct Open { // ICOPEN
    Dword size, type, handler, version, flags, padding;
    std::int64_t error;
    Va reserved[2], node;
};
struct CompressCall { // ICCOMPRESS
    Dword flags, padding;
    Va out, data, in, bits, chunk, result;
    Long frame;
    Dword size, quality, padding2;
    Va previous, previous_bits;
};
struct DecompressCall { // ICDECOMPRESS
    Dword flags, padding;
    Va in, data, out, bits;
    Dword chunk, padding2;
};
struct DecompressExCall { // ICDECOMPRESSEX
    Dword flags, padding;
    Va in, data, out, bits;
    Area target, source;
};
static_assert(sizeof(Info) == 568 && sizeof(Open) == 56 && sizeof(CompressCall) == 88);
static_assert(sizeof(DecompressCall) == 48 && sizeof(DecompressExCall) == 72);

constexpr Dword manager_version = 0x0104;

Dword folded(Dword code) {
    for (int i = 0; i < 32; i += 8)
        if (const auto c = code >> i & 255; c >= 'A' && c <= 'Z') code |= 0x20u << i;
    return code;
}
std::string spelled(Dword code) {
    std::string s;
    for (int i = 0; i < 32; i += 8) s += char(code >> i);
    return s;
}

// A driver known by name, or a function the program installed.
struct Driver {
    Dword type{}, handler{};
    const VideoCodec* codec{};
    std::string module;
    Va function{};
};

struct Compressor {
    Dword type{}, handler{}, mode{};
    const VideoCodec* codec{};
    Va function{}, id{}, module{};
    std::unique_ptr<VideoDecoder> decoder;
    BitmapHeader input{}; // what the decoder was opened for
};

struct Manager : State {
    std::map<Va, std::shared_ptr<Compressor>> open;
    std::vector<Driver> installed;             // functions
    std::optional<std::vector<Driver>> listed; // as registered when first needed
    Va next{0x4943'0010};
};

void copy(std::span<char16_t> out, std::u16string_view text) {
    text = text.substr(0, out.size() - 1);
    std::ranges::copy(text, out.begin());
}

// "vidc.cvid=iccvid.dll" as a driver.
std::optional<Driver> parse(std::string_view name, std::string module) {
    if (name.size() != 9 || name[4] != '.') return {};
    const auto code = [&](std::size_t at) { return fourcc(name[at], name[at + 1], name[at + 2], name[at + 3]); };
    return Driver{code(0), code(5), nullptr, std::move(module), 0};
}

constexpr Name drivers_key = "Software\\Microsoft\\Windows NT\\CurrentVersion\\Drivers32";
constexpr Va local_machine = 0xffffffff80000002;

struct RegistryKey {
    Context& x;
    Va handle{};
    RegistryKey(Context& context, bool create) : x(context) {
        Scratch text(x, 128);
        x.memory.write(text + 16, drivers_key.data(), drivers_key.size());
        const auto error = create ? x.system("advapi32.dll", "RegCreateKeyA", local_machine, text + 16, Va(text))
                                  : x.system("advapi32.dll", "RegOpenKeyA", local_machine, text + 16, Va(text));
        if (!Dword(error)) handle = x.memory.read<Va>(text);
    }
    ~RegistryKey() { if (handle) x.system("advapi32.dll", "RegCloseKey", handle); }
    RegistryKey(const RegistryKey&) = delete;
    RegistryKey& operator=(const RegistryKey&) = delete;
};

std::vector<Driver> registered(Context& x) {
    std::vector<Driver> found;
    const auto add = [&](std::string_view name, std::string module) {
        auto d = parse(name, std::move(module));
        if (!d) return;
        // A prefix may list the codecs that are built in.
        if (folded(d->type) == type_video && find_codec(d->handler)) return;
        if (std::ranges::none_of(found, [&](const Driver& o) { return o.type == d->type && folded(o.handler) == folded(d->handler); }))
            found.push_back(std::move(*d));
    };
    constexpr Dword limit = 4096;
    Scratch buffer(x, 2 * limit + 64);
    const Va name = buffer, value = buffer + limit, sizes = buffer + 2 * limit;
    if (RegistryKey key(x, false); key.handle)
        for (Dword i = 0;; ++i) {
            x.memory.write(sizes, std::array<Dword, 3>{limit, limit, 0});
            if (Dword(x.system("advapi32.dll", "RegEnumValueA", key.handle, i, name, sizes, 0, sizes + 8, value, sizes + 4))) break;
            if (x.memory.read<Dword>(sizes + 8) == 1) add(x.call.narrow(name), x.call.narrow(value));
        }
    x.memory.write(value, "drivers32\0system.ini", 21);
    const auto length = Dword(x.kernel("GetPrivateProfileSectionA", value, name, limit, value + 10));
    std::vector<char> lines = read_array<char>(x.memory, name, std::min(length, limit));
    for (std::string_view rest(lines.data(), lines.size()); !rest.empty();) {
        const auto end = std::min(rest.find('\0'), rest.size());
        const auto line = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (const auto equals = line.find('='); equals != line.npos) add(line.substr(0, equals), std::string(line.substr(equals + 1)));
    }
    return found;
}

const std::vector<Driver>& listed(Context& x) {
    auto& s = x.core.state<Manager>();
    if (!s.listed) {
        std::vector<Driver> all;
        for (const auto& c : video_codecs()) all.push_back({type_video, c.handler, &c, {}, 0});
        for (auto& d : registered(x)) all.push_back(std::move(d));
        if (!s.listed) s.listed = std::move(all);
    }
    return *s.listed;
}

// Every driver that ICInfo and ICLocate go through.
std::vector<Driver> all_drivers(Context& x) {
    auto all = listed(x);
    const auto& functions = x.core.state<Manager>().installed;
    all.insert(all.end(), functions.begin(), functions.end());
    return all;
}

std::optional<Driver> find_driver(Context& x, Dword type, Dword handler) {
    for (const auto& d : x.core.state<Manager>().installed)
        if (folded(d.type) == folded(type) && folded(d.handler) == folded(handler)) return d;
    const auto match = [&](const std::vector<Driver>& list) -> std::optional<Driver> {
        for (const auto& d : list)
            if (folded(d.type) == folded(type) && (folded(d.handler) == folded(handler) || (d.codec && d.codec == find_codec(handler)))) return d;
        return {};
    };
    if (auto d = match(listed(x))) return d;
    // Registered since the list was made.
    return match(registered(x));
}

std::shared_ptr<Compressor> find(Context& x, Va ic) {
    auto& open = x.core.state<Manager>().open;
    const auto it = open.find(ic);
    return it == open.end() ? nullptr : it->second;
}

// ---- The built-in drivers ----------------------------------------------

Dib cut(Dib in, const VideoCodec& codec) {
    in.h.width -= in.h.width % codec.grid;
    in.h.height -= in.h.height % codec.grid;
    return in;
}

Long query_output(const VideoCodec& codec, const Dib& in, const Dib& out) {
    if (!out.plain() || out.h.planes != 1) return bad_format;
    if (out.h.height < 0 && !codec.accepts_top_down && in.h.height > 0) return bad_format;
    const auto small = cut(in, codec);
    const bool same = out.h.width == in.h.width && rows(out.h) == rows(in.h);
    return same || (out.h.width == small.h.width && rows(out.h) == rows(small.h)) ? ok : bad_format;
}

Long query_part(const VideoCodec& codec, const Dib& in, const Dib* out, const Area& from, const Area& to) {
    if (from.x || from.y || from.width != in.h.width || from.height != Long(rows(in.h))) return bad_param;
    if (!out) return ok;
    if (!out->plain() || (out->h.height < 0 && !codec.accepts_top_down)) return bad_format;
    if (to.width != from.width || to.height != from.height) return bad_format;
    return ok;
}

std::array<Dword, 256> uniform_palette() {
    std::array<Dword, 256> p{};
    unsigned n = 0;
    for (unsigned r = 0; r < 6; ++r)
        for (unsigned g = 0; g < 6; ++g)
            for (unsigned b = 0; b < 6; ++b) p[n++] = r * 51 << 16 | g * 51 << 8 | b * 51;
    for (unsigned i = 1; n < 256; ++i, ++n) p[n] = i * 6 * 0x010101;
    return p;
}

Long output_format(Context& x, const VideoCodec& codec, Va source, Va target) {
    auto in = Dib::read(x.memory, source, false);
    if (!codec.reads(in)) return bad_format;
    Dib out;
    out.h = cut(in, codec).h;
    out.h.size = 40;
    out.h.planes = 1;
    out.h.bits = Word(codec.native_bits(in));
    out.h.compression = bi_rgb;
    out.h.image_size = Dword(image_bytes(out.h));
    out.h.x_density = out.h.y_density = 0;
    out.h.colors_used = out.h.colors_important = 0;
    if (in.h.colors_used && out.h.bits <= 8) out.h.colors_used = Dword(in.palette_size());
    const auto bytes = out.header_bytes();
    if (!target) return Long(bytes);
    x.memory.write(target, out.h);
    // Without a count, callers have room for the header only and ask for the
    // palette with ICM_DECOMPRESS_GET_PALETTE.
    if (out.h.bits <= 8 && in.h.colors_used) {
        in = Dib::read(x.memory, source);
        x.memory.write(target + 40, in.colors.data(), 4 * in.colors.size());
    }
    return ok;
}

Long decode(Context& x, Compressor& ic, const DecompressExCall& c, bool part) {
    const auto in = Dib::read(x.memory, c.in);
    const auto out = Dib::read(x.memory, c.out);
    const auto& codec = *ic.codec;
    if (!codec.reads(in) || !sane(in.h) || !out.plain()) return bad_format;
    if (const auto error = part ? query_part(codec, in, &out, c.source, c.target) : query_output(codec, in, out)) return error;
    const auto key = [](const BitmapHeader& h) { return std::tuple(h.width, h.height, h.bits, h.compression); };
    if (!ic.decoder || key(ic.input) != key(in.h)) {
        ic.decoder = codec.open(in);
        ic.input = in.h;
    }
    auto& decoder = *ic.decoder;
    if (in.h.bits <= 8) decoder.frame.palette = in.colors; // changes with 'pc' chunks
    if (c.flags & 0x10000000) return ok; // ICDECOMPRESS_NULLFRAME
    const std::size_t bytes = in.h.image_size ? in.h.image_size : in.plain() ? image_bytes(in.h) : 0;
    if (!decoder.decode(read_array<Byte>(x.memory, c.data, bytes)) && bytes) return failure;
    if (c.flags & 0x20000000) return ok; // ICDECOMPRESS_PREROLL
    const Area whole{0, 0, decoder.frame.width, decoder.frame.height};
    auto target = whole;
    if (part) { target.x = c.target.x; target.y = c.target.y; }
    // The bitmap may be larger than what is drawn into it.
    std::vector<Byte> bits(image_bytes(out.h));
    if (target.x || target.y || whole.width != out.h.width || whole.height != Long(rows(out.h)))
        x.memory.read(c.bits, bits.data(), bits.size());
    decoder.frame.store(out, bits, whole, target);
    x.memory.write(c.bits, bits.data(), bits.size());
    return ok;
}

Long encode(Context& x, const VideoEncoder& encoder, const CompressCall& c) {
    const auto in = Dib::read(x.memory, c.in, false);
    if (!encoder.takes(in)) return bad_format;
    const auto size = image_bytes(in.h);
    const auto next = read_array<Byte>(x.memory, c.bits, size);
    std::vector<Byte> previous;
    const bool key = (c.flags & 1) || !c.previous || !c.previous_bits;
    if (!key) {
        const auto old = Dib::read(x.memory, c.previous, false);
        if (std::tie(old.h.width, old.h.height, old.h.bits, old.h.compression) !=
            std::tie(in.h.width, in.h.height, in.h.bits, in.h.compression)) return bad_format;
        previous = read_array<Byte>(x.memory, c.previous_bits, size);
    }
    const auto packed = encoder.encode(in, next, previous, c.quality, c.size);
    x.memory.write(c.data, packed.data(), packed.size());
    x.memory.write<Dword>(c.out + offsetof(BitmapHeader, image_size), Dword(packed.size()));
    if (c.chunk) x.memory.write<Dword>(c.chunk, fourcc('0', '0', 'd', 'c'));
    if (c.result) x.memory.write<Dword>(c.result, 2 | (key ? 0x10 : 0)); // AVIIF_TWOCC, AVIIF_KEYFRAME
    return ok;
}

std::int64_t builtin(Context& x, Compressor& ic, Dword message, Va first, Va second) {
    const auto& codec = *ic.codec;
    const auto* const encoder = codec.encoder;
    const bool encodes = encoder != nullptr;
    auto& m = x.memory;
    const auto input = [&] { return Dib::read(m, first, false); };
    switch (message) {
    case icm_get_info: {
        if (!first) return sizeof(Info);
        Info info{};
        info.size = sizeof(info);
        info.type = type_video;
        info.handler = codec.identity;
        info.flags = codec.flags;
        info.version = 0x10000;
        info.manager = manager_version;
        copy(info.name, codec.name);
        copy(info.description, codec.description);
        const auto size = std::min<std::size_t>(Dword(second), sizeof(info));
        m.write(first, &info, size);
        return std::int64_t(size);
    }
    case icm_get_state: case icm_set_state: return 0;
    case icm_get_default_quality:
        if (!encodes) return unsupported;
        if (first) m.write<Dword>(first, 8500);
        return ok;
    case icm_default_key_rate:
        if (!encodes) return unsupported;
        if (first) m.write<Dword>(first, 15);
        return ok;

    case icm_compress_query: {
        if (!encodes || !first) return encodes ? bad_param : unsupported;
        const auto in = input();
        if (!encoder->takes(in)) return bad_format;
        if (!second) return ok;
        const auto out = m.read<BitmapHeader>(second);
        return out.compression == encoder->compression && out.bits == encoder->bits && out.width == in.h.width && rows(out) == rows(in.h) ? ok : bad_format;
    }
    case icm_compress_get_format: {
        if (!encodes) return unsupported;
        auto in = input();
        if (!encoder->takes(in)) return bad_format;
        if (!second) return std::int64_t(encoder->bits > 8 ? 40 : in.header_bytes());
        in = Dib::read(m, first);
        auto h = in.h;
        h.size = 40;
        h.height = Long(rows(h));
        h.bits = Word(encoder->bits);
        h.compression = encoder->compression;
        h.image_size = encoder->limit(h);
        h.colors_used = encoder->bits > 8 ? 0 : Dword(in.palette_size());
        m.write(second, h);
        if (encoder->bits <= 8) m.write(second + 40, in.colors.data(), 4 * in.colors.size());
        return ok;
    }
    case icm_compress_get_size: {
        const auto in = input();
        return encodes && encoder->takes(in) ? encoder->limit(in.h) : 0;
    }
    case icm_compress_begin: return !encodes ? unsupported : encoder->takes(input()) ? ok : bad_format;
    case icm_compress: return encodes ? encode(x, *encoder, m.read<CompressCall>(first)) : unsupported;
    case icm_compress_end: case icm_frames_info: return encodes ? ok : unsupported;

    case icm_decompress_get_format: return first ? output_format(x, codec, first, second) : bad_param;
    case icm_decompress_query: {
        const auto in = input();
        if (!codec.reads(in)) return bad_format;
        return second ? query_output(codec, in, Dib::read(m, second, false)) : ok;
    }
    case icm_decompress_begin: {
        const auto in = Dib::read(m, first, false);
        if (!codec.reads(in) || !sane(in.h)) return bad_format;
        if (second)
            if (const auto error = query_output(codec, in, Dib::read(m, second, false))) return error;
        ic.decoder = codec.open(Dib::read(m, first));
        ic.input = in.h;
        return ok;
    }
    case icm_decompress: {
        const auto c = m.read<DecompressCall>(first);
        return decode(x, ic, {c.flags, 0, c.in, c.data, c.out, c.bits, {}, {}}, false);
    }
    case icm_decompress_end: case icm_decompress_ex_end: ic.decoder.reset(); return ok;
    case icm_decompress_get_palette: {
        const auto in = Dib::read(m, first);
        if (!codec.reads(in)) return bad_format;
        if (!second) return bad_param;
        auto out = m.read<BitmapHeader>(second);
        out.bits = 8;
        if (in.h.bits <= 8) {
            out.colors_used = Dword(in.colors.size());
            m.write(second + 40, in.colors.data(), 4 * in.colors.size());
        } else {
            out.colors_used = 256;
            m.write(second + 40, uniform_palette());
        }
        m.write(second, out);
        return ok;
    }
    case icm_decompress_ex_query: case icm_decompress_ex_begin: {
        const auto c = m.read<DecompressExCall>(first);
        const auto in = Dib::read(m, c.in, false);
        if (!codec.reads(in)) return bad_format;
        std::optional<Dib> out;
        if (c.out) out = Dib::read(m, c.out, false);
        if (const auto error = query_part(codec, in, out ? &*out : nullptr, c.source, c.target)) return error;
        if (message == icm_decompress_ex_begin) {
            if (!sane(in.h)) return bad_format;
            ic.decoder = codec.open(Dib::read(m, c.in));
            ic.input = in.h;
        }
        return ok;
    }
    case icm_decompress_ex: return decode(x, ic, m.read<DecompressExCall>(first), true);
    default: return message >= icm_user ? unsupported : 0;
    }
}

std::int64_t to_guest(Context& x, const Compressor& ic, Dword message, Va first, Va second, Va token) {
    return Long(x.guest(ic.function, {ic.id, token, message, first, second}));
}

Va open_driver(Context& x, const Driver& d, Dword type, Dword handler, Dword mode) {
    auto ic = std::make_shared<Compressor>();
    ic->type = type;
    ic->handler = handler;
    ic->mode = mode;
    ic->codec = d.codec;
    ic->function = d.function;
    const auto token = x.core.state<Manager>().next += 16;
    if (d.codec) {
        if ((mode == mode_compress || mode == mode_fast_compress) && !d.codec->encoder) return 0;
        if (mode == mode_draw) return 0;
    } else {
        Scratch open(x, sizeof(Open) + d.module.size() + 16);
        if (!ic->function) {
            const auto text = open + sizeof(Open);
            x.memory.write(text, d.module.c_str(), d.module.size() + 1);
            ic->module = x.kernel("LoadLibraryA", text);
            if (!ic->module) return 0;
            x.memory.write(text, "DriverProc", 11);
            ic->function = x.kernel("GetProcAddress", ic->module, text);
        }
        Open data{sizeof(Open), type, handler, manager_version, mode, 0, 0, {}, 0};
        x.memory.write(open, data);
        if (ic->function && to_guest(x, *ic, driver_load, 0, 0, token)) {
            to_guest(x, *ic, driver_enable, 0, 0, token);
            ic->id = x.guest(ic->function, {0, token, driver_open, 0, Va(open)});
        }
        if (!ic->id) {
            if (ic->module) x.kernel("FreeLibrary", ic->module);
            return 0;
        }
    }
    x.core.state<Manager>().open[token] = std::move(ic);
    return token;
}

} // namespace

std::int64_t send(Context& x, Va token, Dword message, Va first, Va second) {
    const auto ic = find(x, token);
    if (!ic) return bad_handle;
    return ic->codec ? builtin(x, *ic, message, first, second) : to_guest(x, *ic, message, first, second, token);
}

Va open(Context& x, Dword type, Dword handler, Dword mode) {
    if (!handler) { // the default codec
        for (const auto& d : all_drivers(x))
            if (folded(d.type) == folded(type))
                if (const auto ic = open_driver(x, d, type, d.handler, mode)) return ic;
        return 0;
    }
    const auto driver = find_driver(x, type, handler);
    return driver ? open_driver(x, *driver, type, handler, mode) : 0;
}

Long close(Context& x, Va token) {
    const auto ic = find(x, token);
    if (!ic) return bad_handle;
    if (!ic->codec) {
        to_guest(x, *ic, driver_close, 0, 0, token);
        to_guest(x, *ic, driver_disable, 0, 0, token);
        to_guest(x, *ic, driver_free, 0, 0, token);
        if (ic->module) x.kernel("FreeLibrary", ic->module);
    }
    x.core.state<Manager>().open.erase(token);
    return ok;
}

Va locate(Context& x, Dword type, Dword handler, Va in, Va out, Dword mode) {
    Dword query;
    switch (mode) {
    case mode_compress: case mode_fast_compress: query = icm_compress_query; break;
    case mode_decompress: case mode_fast_decompress: query = icm_decompress_query; break;
    case mode_draw: query = icm_draw_query; break;
    default: return 0;
    }
    const auto accept = [&](Va ic) {
        if (!ic) return false;
        if (send(x, ic, query, in, out) == ok) return true;
        close(x, ic);
        return false;
    };
    if (handler)
        if (const auto ic = open(x, type, handler, mode); accept(ic)) return ic;
    for (const auto& d : all_drivers(x))
        if (folded(d.type) == folded(type))
            if (const auto ic = open_driver(x, d, type, d.handler, mode); accept(ic)) return ic;
    return 0;
}

std::vector<Byte> decompressed_format(Context& x, Va ic, Va in) {
    const auto size = send(x, ic, icm_decompress_get_format, in);
    if (size < 40 || size > 4096) return {};
    Scratch out(x, std::size_t(size) + 4 * 256);
    if (send(x, ic, icm_decompress_get_format, in, out)) return {};
    if (const auto h = x.memory.read<BitmapHeader>(out); h.bits <= 8 && !h.colors_used) send(x, ic, icm_decompress_get_palette, in, out);
    return read_array<Byte>(x.memory, out, Dib::read(x.memory, out, false).header_bytes());
}

Long decompress(Context& x, Va ic, Dword flags, Va in, Va data, Va out, Va bits) {
    Scratch call(x, sizeof(DecompressCall));
    x.memory.write(call, DecompressCall{flags, 0, in, data, out, bits, 0, 0});
    return Long(send(x, ic, icm_decompress, call, sizeof(DecompressCall)));
}

Long compress(Context& x, Va ic, const Compression& c) {
    Scratch call(x, sizeof(CompressCall));
    x.memory.write(call, CompressCall{c.flags, 0, c.out, c.data, c.in, c.bits, c.chunk, c.result, c.frame, c.size, c.quality, 0,
                                      c.previous, c.previous_bits});
    return Long(send(x, ic, icm_compress, call, sizeof(CompressCall)));
}

// ---- Exports -----------------------------------------------------------

namespace {

Va ICOpen(Context& x) { return open(x, x.u32(0), x.u32(1), x.u32(2)); }
Va ICOpenFunction(Context& x) {
    return x.arg(3) ? open_driver(x, {x.u32(0), x.u32(1), nullptr, {}, x.arg(3)}, x.u32(0), x.u32(1), x.u32(2)) : 0;
}
Va ICClose(Context& x) { return Va(std::int64_t(close(x, x.arg(0)))); }
Va ICSendMessage(Context& x) { return Va(send(x, x.arg(0), x.u32(1), x.arg(2), x.arg(3))); }
Va ICLocate(Context& x) { return locate(x, x.u32(0), x.u32(1), x.arg(2), x.arg(3), Word(x.arg(4))); }

Va ICGetInfo(Context& x) {
    const auto ic = find(x, x.arg(0));
    if (!ic) return Va(std::int64_t(bad_handle));
    if (!x.arg(1)) return 0;
    Info info{};
    info.size = sizeof(info);
    info.type = ic->type;
    info.handler = ic->handler;
    info.manager = manager_version;
    if (ic->codec) copy(info.driver, ic->codec->driver);
    const auto size = std::min<std::size_t>(x.u32(2), sizeof(info));
    x.memory.write(x.arg(1), &info, size);
    const auto result = send(x, x.arg(0), icm_get_info, x.arg(1), size);
    if (ic->codec && size == sizeof(info)) x.memory.write(x.arg(1) + offsetof(Info, driver), info.driver);
    return Va(result);
}

Va ICInfo(Context& x) {
    const auto type = x.u32(0), handler = x.u32(1);
    const auto out = x.arg(2);
    if (!out) return 0;
    Info info{};
    info.size = sizeof(info);
    info.type = type;
    info.handler = handler;
    info.manager = manager_version;
    std::optional<Driver> driver;
    if (handler < 0x10000) { // an index
        auto left = handler;
        for (const auto& d : all_drivers(x))
            if ((!type || folded(d.type) == folded(type)) && !left--) { driver = d; break; }
    } else if (type) {
        driver = find_driver(x, type, handler);
    }
    if (driver && driver->function) {
        info.type = info.handler = 0;
        x.memory.write(out, info);
        return Long(x.guest(driver->function, {0, 0, icm_get_info, out, sizeof(info)})) == Long(sizeof(info));
    }
    if (driver) {
        info.type = driver->type;
        info.handler = driver->handler;
        copy(info.driver, driver->codec ? std::u16string(driver->codec->driver) : widen(driver->module));
    }
    x.memory.write(out, info);
    return driver.has_value();
}

Va ICInstall(Context& x) {
    const auto type = x.u32(0), handler = x.u32(1), flags = x.u32(4);
    if ((flags & 0xf) == 1) { // ICINSTALL_FUNCTION
        auto& functions = x.core.state<Manager>().installed;
        for (const auto& d : functions)
            if (folded(d.type) == folded(type) && folded(d.handler) == folded(handler)) return 0;
        if (!x.arg(2)) return 0;
        functions.push_back({type, handler, nullptr, {}, x.arg(2)});
        return 1;
    }
    if ((flags & 0xf) != 2 || !x.arg(2)) return 0; // ICINSTALL_DRIVER
    const bool wide = flags & 0x8000;
    const auto module = x.text(x.arg(2), wide);
    RegistryKey key(x, true);
    if (!key.handle) return 0;
    Scratch text(x, 32 + 2 * module.size() + 2);
    x.memory.write(text, (spelled(type) + '.' + spelled(handler)).c_str(), 10);
    if (wide) {
        std::u16string name = widen(spelled(type) + '.' + spelled(handler));
        x.memory.write(text, name.c_str(), 20);
        x.memory.write(text + 32, module.c_str(), 2 * module.size() + 2);
        return !Dword(x.system("advapi32.dll", "RegSetValueExW", key.handle, Va(text), 0, 1, text + 32, 2 * module.size() + 2));
    }
    return !Dword(x.system("advapi32.dll", "RegSetValueExA", key.handle, Va(text), 0, 1, x.arg(2), x.call.narrow(x.arg(2)).size() + 1));
}

Va ICRemove(Context& x) {
    const auto type = x.u32(0), handler = x.u32(1);
    if (std::erase_if(x.core.state<Manager>().installed,
                      [&](const Driver& d) { return folded(d.type) == folded(type) && folded(d.handler) == folded(handler); })) return 1;
    RegistryKey key(x, false);
    if (!key.handle) return 0;
    Scratch text(x, 16);
    x.memory.write(text, (spelled(type) + '.' + spelled(handler)).c_str(), 10);
    return !Dword(x.system("advapi32.dll", "RegDeleteValueA", key.handle, Va(text)));
}

Va ICDecompress(Context& x) {
    return Dword(decompress(x, x.arg(0), x.u32(1), x.arg(2), x.arg(3), x.arg(4), x.arg(5)));
}
Va ICCompress(Context& x) {
    return Dword(compress(x, x.arg(0), {x.u32(1), x.arg(2), x.arg(3), x.arg(4), x.arg(5), x.arg(6), x.arg(7), x.i32(8), x.u32(9),
                                        x.u32(10), x.arg(11), x.arg(12)}));
}

Va ICDrawBegin(Context& x) {
    struct { Dword flags, padding; Va palette, window, dc; Area target; Va in; Area source; Dword rate, scale; } call{
        x.u32(1), 0, x.arg(2), x.arg(3), x.arg(4), {x.i32(5), x.i32(6), x.i32(7), x.i32(8)}, x.arg(9),
        {x.i32(10), x.i32(11), x.i32(12), x.i32(13)}, x.u32(14), x.u32(15)};
    static_assert(sizeof(call) == 80);
    Scratch guest(x, sizeof(call));
    x.memory.write(guest, &call, sizeof(call));
    return Dword(send(x, x.arg(0), icm_draw_begin, guest, sizeof(call)));
}
Va ICDraw(Context& x) {
    struct { Dword flags, padding; Va format, data; Dword size; Long time; } call{x.u32(1), 0, x.arg(2), x.arg(3), x.u32(4), x.i32(5)};
    Scratch guest(x, sizeof(call));
    x.memory.write(guest, &call, sizeof(call));
    return Dword(send(x, x.arg(0), icm_draw, guest, sizeof(call)));
}

Va ICGetDisplayFormat(Context& x) {
    const auto in = x.arg(1), out = x.arg(2);
    if (!in || !out) return 0;
    auto bits = x.i32(3);
    auto width = x.i32(4), height = x.i32(5);
    const auto source = x.memory.read<BitmapHeader>(in);
    const auto given = x.arg(0);
    const auto ic = given ? given : locate(x, type_video, 0, in, 0, mode_decompress);
    if (!ic) return 0;
    const auto fail = [&]() -> Va {
        if (!given) close(x, ic);
        return 0;
    };
    if (send(x, ic, icm_decompress_query, in)) return fail();
    if (width <= 0 || height <= 0) { width = source.width; height = source.height; }
    if (!bits) {
        const auto dc = x.user("GetDC", 0);
        bits = Long(x.gdi("GetDeviceCaps", dc, 12)) * Long(x.gdi("GetDeviceCaps", dc, 14)); // BITSPIXEL, PLANES
        x.user("ReleaseDC", 0, dc);
    }
    struct Try { Long bits; Dword compression; bool original; };
    std::vector<Try> tries;
    if (bits != 16 && bits != 24 && bits != 32) tries.push_back({bits, bi_rgb, false});
    if (bits <= 16) tries.insert(tries.end(), {{16, bi_rgb, false}, {16, bi_bitfields, false}});
    if (bits <= 24) tries.push_back({24, bi_rgb, false});
    tries.insert(tries.end(), {{32, bi_rgb, false}, {32, bi_rgb, true}});
    for (const auto& t : tries) {
        auto h = source;
        h.size = 40;
        h.bits = Word(t.bits);
        h.compression = t.compression;
        if (!t.original) { h.width = width; h.height = height; }
        h.image_size = Dword(image_bytes(h));
        x.memory.write(out, h);
        if (t.compression == bi_bitfields) x.memory.write(out + 40, std::array<Dword, 3>{0xf800, 0x7e0, 0x1f});
        if (send(x, ic, icm_decompress_query, in, out)) continue;
        if (t.bits <= 8) send(x, ic, icm_decompress_get_palette, in, out);
        return ic;
    }
    return send(x, ic, icm_decompress_get_format, in, out) ? fail() : ic;
}

Va allocate(Context& x, std::size_t size) { return x.kernel("GlobalAlloc", 0x40, size); }
Va reserve(Context& x, std::size_t size) {
    const auto p = allocate(x, size);
    if (!p) throw std::bad_alloc();
    return p;
}

// The header `ic` produces for `in`, in new global memory with room for the picture.
Va new_format(Context& x, Va ic, Dword message, Va in, bool with_bits, std::size_t* header = nullptr) {
    const auto size = send(x, ic, message, in);
    if (size < 40) return 0;
    const auto format = reserve(x, std::size_t(size));
    if (send(x, ic, message, in, format)) {
        x.kernel("GlobalFree", format);
        return 0;
    }
    if (const auto h = x.memory.read<BitmapHeader>(format); message == icm_decompress_get_format && h.bits <= 8 && !h.colors_used)
        send(x, ic, icm_decompress_get_palette, in, format);
    const auto dib = Dib::read(x.memory, format, false);
    if (header) *header = dib.header_bytes();
    if (!with_bits) return format;
    const auto bits = message == icm_compress_get_format ? std::size_t(Dword(send(x, ic, icm_compress_get_size, in, format)))
                                                         : image_bytes(dib.h);
    const auto whole = reserve(x, dib.header_bytes() + bits);
    const auto bytes = read_array<Byte>(x.memory, format, dib.header_bytes());
    x.memory.write(whole, bytes.data(), bytes.size());
    x.kernel("GlobalFree", format);
    return whole;
}

Va ICImageDecompress(Context& x) {
    const auto in = x.arg(2);
    if (!in) return 0;
    auto bits = x.arg(3);
    const auto source = Dib::read(x.memory, in, false);
    if (!bits) bits = in + source.header_bytes();
    const auto ic = x.arg(0) ? x.arg(0) : locate(x, type_video, 0, in, x.arg(4), mode_decompress);
    if (!ic) return 0;
    Va result{};
    std::size_t header{};
    if (x.arg(4)) {
        const auto out = Dib::read(x.memory, x.arg(4), false);
        header = out.header_bytes();
        result = reserve(x, header + image_bytes(out.h));
        const auto bytes = read_array<Byte>(x.memory, x.arg(4), header);
        x.memory.write(result, bytes.data(), bytes.size());
    } else {
        result = new_format(x, ic, icm_decompress_get_format, in, true, &header);
    }
    if (result) {
        auto error = Long(send(x, ic, icm_decompress_begin, in, result));
        if (!error) {
            error = decompress(x, ic, 0, in, bits, result, result + header);
            send(x, ic, icm_decompress_end);
        }
        if (error) {
            x.kernel("GlobalFree", result);
            result = 0;
        }
    }
    if (!x.arg(0)) close(x, ic);
    return result;
}

Va ICImageCompress(Context& x) {
    const auto in = x.arg(2);
    if (!in) return 0;
    const auto source = Dib::read(x.memory, in, false);
    const auto bits = x.arg(3) ? x.arg(3) : in + source.header_bytes();
    const auto ic = x.arg(0) ? x.arg(0) : locate(x, type_video, 0, in, x.arg(4), mode_compress);
    if (!ic) return 0;
    std::size_t header{};
    auto result = new_format(x, ic, icm_compress_get_format, in, true, &header);
    if (result) {
        auto error = Long(send(x, ic, icm_compress_begin, in, result));
        if (!error) {
            Dword quality = x.u32(5);
            Scratch cell(x, 16);
            if (quality == 0xffffffff && !send(x, ic, icm_get_default_quality, cell)) quality = x.memory.read<Dword>(cell);
            Compression c;
            c.flags = 1;
            c.out = result;
            c.data = result + header;
            c.in = in;
            c.bits = bits;
            c.chunk = cell;
            c.result = cell + 8;
            c.quality = quality;
            error = compress(x, ic, c);
            send(x, ic, icm_compress_end);
        }
        if (error) {
            x.kernel("GlobalFree", result);
            result = 0;
        } else {
            x.put<Dword>(6, Dword(header) + x.memory.read<Dword>(result + offsetof(BitmapHeader, image_size)));
        }
    }
    if (!x.arg(0)) close(x, ic);
    return result;
}

// ---- Compressing a sequence --------------------------------------------

struct Vars { // COMPVARS
    Long size;
    Dword flags;
    Va ic;
    Dword type, handler;
    Va in, out, bits, previous;
    Long frame, key, rate, quality, since_key, padding;
    Va state;
    Long state_size, padding2;
};
static_assert(sizeof(Vars) == 96);
constexpr Dword vars_valid = 1;

void free_buffers(Context& x, Vars& v) {
    for (auto* p : {&v.in, &v.out, &v.bits, &v.previous})
        if (const auto address = std::exchange(*p, 0)) x.kernel("GlobalFree", address);
}

Va ICSeqCompressFrameStart(Context& x) {
    auto v = x.memory.read<Vars>(x.arg(0));
    const auto in = x.arg(1);
    const auto source = Dib::read(x.memory, in, false);
    const auto header = source.header_bytes();
    v.in = reserve(x, header);
    const auto bytes = read_array<Byte>(x.memory, in, header);
    x.memory.write(v.in, bytes.data(), bytes.size());
    v.out = v.bits = v.previous = 0;
    v.out = new_format(x, v.ic, icm_compress_get_format, v.in, false);
    bool good = v.out && !send(x, v.ic, icm_compress_begin, v.in, v.out);
    if (good) {
        v.bits = reserve(x, std::size_t(Dword(send(x, v.ic, icm_compress_get_size, v.in, v.out))) + 16);
        // Differences are made against what the reader of the file sees.
        if (!send(x, v.ic, icm_decompress_begin, v.out, v.in)) v.previous = reserve(x, image_bytes(source.h) + 16);
        if (v.quality == -1) {
            Scratch cell(x, 4);
            if (!send(x, v.ic, icm_get_default_quality, cell)) v.quality = x.memory.read<Long>(cell);
        }
    } else {
        free_buffers(x, v);
    }
    v.frame = v.since_key = 0;
    x.memory.write(x.arg(0), v);
    return good;
}

Va ICSeqCompressFrame(Context& x) {
    auto v = x.memory.read<Vars>(x.arg(0));
    if (!v.bits) return 0;
    const bool key = !v.frame || !v.previous || (v.key > 0 && v.since_key >= v.key);
    Scratch cell(x, 16);
    Compression c;
    c.flags = key;
    c.out = v.out;
    c.data = v.bits;
    c.in = v.in;
    c.bits = x.arg(2);
    c.chunk = cell;
    c.result = cell + 8;
    c.frame = v.frame;
    c.size = v.rate > 0 ? Dword(v.rate) * 1024 : 0;
    c.quality = Dword(v.quality);
    if (!key) {
        c.previous = v.in;
        c.previous_bits = v.previous;
    }
    if (compress(x, v.ic, c)) return 0;
    if (v.previous && decompress(x, v.ic, key ? 0 : 0x08000000, v.out, v.bits, v.in, v.previous)) {
        x.kernel("GlobalFree", v.previous); // from here on every frame is complete
        v.previous = 0;
    }
    ++v.frame;
    v.since_key = key ? 1 : v.since_key + 1;
    x.put<Dword>(3, x.memory.read<Dword>(cell + 8) & 0x10 ? 1 : 0);
    x.put<Dword>(4, x.memory.read<Dword>(v.out + offsetof(BitmapHeader, image_size)));
    x.memory.write(x.arg(0), v);
    return v.bits;
}

Va ICSeqCompressFrameEnd(Context& x) {
    auto v = x.memory.read<Vars>(x.arg(0));
    if (v.ic && v.bits) {
        send(x, v.ic, icm_compress_end);
        if (v.previous) send(x, v.ic, icm_decompress_end);
    }
    free_buffers(x, v);
    x.memory.write(x.arg(0), v);
    return 0;
}

Va ICCompressorFree(Context& x) {
    if (!x.arg(0)) return 0;
    auto v = x.memory.read<Vars>(x.arg(0));
    if (v.size != sizeof(Vars)) return 0;
    if (v.ic) close(x, std::exchange(v.ic, 0));
    free_buffers(x, v);
    if (v.state) x.kernel("GlobalFree", std::exchange(v.state, 0));
    v.flags = 0;
    x.memory.write(x.arg(0), v);
    return 0;
}

// ---- Choosing a compressor ---------------------------------------------

struct Choice {
    std::vector<Driver> drivers;
    std::vector<std::u16string> names;
    Va vars{};
    Dword flags{};
};
struct Choices : State { std::map<Va, Choice> open; }; // by dialog parameter

constexpr Dword id_list = 100, id_quality = 101, id_key = 102, id_configure = 103, id_about = 104;

Va CompressorDialog(Context& x) {
    const auto window = x.arg(0);
    const auto message = x.u32(1);
    if (message == 0x110) x.user("SetPropW", window, 0xc0de, x.arg(3)); // WM_INITDIALOG
    const auto token = x.user("GetPropW", window, 0xc0de);
    auto& open = x.core.state<Choices>().open;
    const auto it = open.find(token);
    if (it == open.end()) return 0;
    const auto choice = it->second;
    const auto selected = [&] { return Dword(x.user("SendDlgItemMessageW", window, id_list, 0x147, 0, 0)); }; // CB_GETCURSEL
    const auto temporary = [&](auto body) { // with the selected driver open
        const auto i = selected();
        if (i >= choice.drivers.size()) return;
        const auto& d = choice.drivers[i];
        if (const auto ic = open_driver(x, d, d.type, d.handler, mode_query)) {
            body(ic);
            close(x, ic);
        }
    };
    const auto changed = [&] {
        bool configure = false, about = false;
        temporary([&](Va ic) {
            configure = !send(x, ic, icm_configure, ~Va{}, 0);
            about = !send(x, ic, icm_about, ~Va{}, 0);
        });
        x.user("EnableWindow", x.user("GetDlgItem", window, id_configure), configure);
        x.user("EnableWindow", x.user("GetDlgItem", window, id_about), about);
    };
    if (message == 0x110) {
        auto v = x.memory.read<Vars>(choice.vars);
        Dword current = 0;
        for (Dword i = 0; i < choice.drivers.size(); ++i) {
            Scratch text(x, 2 * choice.names[i].size() + 2);
            put_text(x.memory, text, choice.names[i].size() + 1, choice.names[i], true);
            x.user("SendDlgItemMessageW", window, id_list, 0x143, 0, Va(text)); // CB_ADDSTRING
            if (v.flags & vars_valid && folded(choice.drivers[i].handler) == folded(v.handler)) current = i;
        }
        x.user("SendDlgItemMessageW", window, id_list, 0x14e, current, 0); // CB_SETCURSEL
        x.user("SetDlgItemInt", window, id_quality, v.flags & vars_valid && v.quality >= 0 ? v.quality / 100 : 85, 0);
        x.user("SetDlgItemInt", window, id_key, v.flags & vars_valid ? v.key : 15, 0);
        changed();
        return 1;
    }
    if (message != 0x111) return 0; // WM_COMMAND
    switch (x.u32(2) & 0xffff) {
    case id_list: if (x.u32(2) >> 16 == 1) changed(); return 1; // CBN_SELCHANGE
    case id_configure: temporary([&](Va ic) { send(x, ic, icm_configure, window); }); return 1;
    case id_about: temporary([&](Va ic) { send(x, ic, icm_about, window); }); return 1;
    case 1: {
        const auto i = selected();
        if (i >= choice.drivers.size()) return 1;
        auto v = x.memory.read<Vars>(choice.vars);
        const auto& d = choice.drivers[i];
        if (v.flags & vars_valid && v.ic) close(x, v.ic);
        v.size = sizeof(Vars);
        v.flags = vars_valid;
        v.type = d.type;
        v.handler = d.handler;
        v.ic = open_driver(x, d, d.type, d.handler, mode_compress);
        v.quality = std::clamp(Long(x.user("GetDlgItemInt", window, id_quality, 0, 0)), 0, 100) * 100;
        v.key = Long(x.user("GetDlgItemInt", window, id_key, 0, 0));
        x.memory.write(choice.vars, v);
        x.user("RemovePropW", window, 0xc0de);
        x.user("EndDialog", window, 1);
        return 1;
    }
    case 2:
        x.user("RemovePropW", window, 0xc0de);
        x.user("EndDialog", window, 0);
        return 1;
    }
    return 0;
}

Va ICCompressorChoose(Context& x) {
    if (!x.arg(4) || x.memory.read<Long>(x.arg(4)) != sizeof(Vars)) return 0;
    Choice choice;
    choice.flags = x.u32(1);
    choice.vars = x.arg(4);
    Scratch info(x, sizeof(Info));
    for (const auto& d : all_drivers(x)) {
        if (folded(d.type) != type_video) continue;
        const auto ic = open_driver(x, d, d.type, d.handler, mode_compress);
        if (!ic) continue;
        const bool usable = !x.arg(2) || choice.flags & 8 || !send(x, ic, icm_compress_query, x.arg(2)); // ICMF_CHOOSE_ALLCOMPRESSORS
        if (usable) {
            x.memory.write(info, Info{sizeof(Info), 0, 0, 0, 0, 0, {}, {}, {}});
            send(x, ic, icm_get_info, info, sizeof(Info));
            const auto text = x.memory.read<Info>(info);
            choice.drivers.push_back(d);
            choice.names.emplace_back(text.description);
        }
        close(x, ic);
    }
    const auto title = x.arg(5) ? x.text(x.arg(5), false) : u"Video Compression";
    Template dialog(title, 220, 110);
    dialog.item(0x82, 0, {8, 8, 100, 10}, 0xffff, u"&Compressor:");
    dialog.item(0x85, 0x00210003, {8, 20, 140, 100}, Word(id_list), u""); // DROPDOWNLIST|VSCROLL|TABSTOP
    dialog.item(0x82, 0, {8, 44, 90, 10}, 0xffff, u"Compression &Quality:");
    dialog.item(0x81, 0x00812000, {100, 42, 30, 13}, Word(id_quality), u""); // NUMBER|BORDER|TABSTOP
    dialog.item(0x82, 0, {8, 62, 90, 10}, 0xffff, u"&Key Frame Every (frames):");
    dialog.item(0x81, 0x00812000, {100, 60, 30, 13}, Word(id_key), u"");
    dialog.item(0x80, 0x00010001, {162, 8, 50, 14}, 1, u"OK");
    dialog.item(0x80, 0x00010000, {162, 26, 50, 14}, 2, u"Cancel");
    dialog.item(0x80, 0x00010000, {162, 48, 50, 14}, Word(id_configure), u"Con&figure...");
    dialog.item(0x80, 0x00010000, {162, 66, 50, 14}, Word(id_about), u"&About...");
    Scratch memory(x, dialog.bytes().size());
    x.memory.write(memory, dialog.bytes().data(), dialog.bytes().size());
    const auto token = x.core.next_token++;
    x.core.state<Choices>().open[token] = std::move(choice);
    const auto result = x.user("DialogBoxIndirectParamW", 0, Va(memory), x.arg(0), x.core.service("media", "CompressorDialog"), token);
    x.core.state<Choices>().open.erase(token);
    return Long(result) == 1;
}

Va VideoForWindowsVersion(Context&) { return 0x040003b6; }

} // namespace
} // namespace vfw

#define VFW(name) {"msvfw32.dll", #name, vfw::name}
std::span<const Export> vfw_exports() {
    static constexpr Export exports[] = {
        {"msvfw32.dll", "VideoForWindowsVersion", vfw::VideoForWindowsVersion, 2},
        VFW(ICClose), VFW(ICCompress), VFW(ICCompressorChoose), VFW(ICCompressorFree), VFW(ICDecompress), VFW(ICDraw),
        VFW(ICDrawBegin), VFW(ICGetDisplayFormat), VFW(ICGetInfo), VFW(ICImageCompress), VFW(ICImageDecompress), VFW(ICInfo),
        VFW(ICInstall), VFW(ICLocate), VFW(ICOpen), VFW(ICOpenFunction), VFW(ICRemove), VFW(ICSendMessage),
        VFW(ICSeqCompressFrame), VFW(ICSeqCompressFrameEnd), VFW(ICSeqCompressFrameStart),
        {"media", "CompressorDialog", vfw::CompressorDialog},
    };
    return exports;
}

} // namespace transmute::win64::media
