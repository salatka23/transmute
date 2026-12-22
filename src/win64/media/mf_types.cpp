#include "win64/media/mf.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <numeric>

// Media types and the structures they convert to and from.
namespace transmute::win64::media::mf {

// ---- Pictures ----------------------------------------------------------

namespace {

constexpr Guid video_rgb1 = media_guid(118), video_rgb4 = media_guid(fourcc('4', 'P', 'x', 'x'));
constexpr Guid video_argb1555 = media_guid(25), video_argb4444 = media_guid(26), video_a2b10g10r10 = media_guid(35);
constexpr Guid audio_raw_aac = media_guid(0xff);
constexpr Guid video_mpeg1_packet = guid(0xe436eb80, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70});

// DirectShow's names for RGB, with those Media Foundation gives them. The two
// ten bit formats trade names.
constexpr std::pair<Guid, Guid> rgb_names[] = {
    {am_rgb1, video_rgb1}, {am_rgb4, video_rgb4}, {am_rgb8, video_rgb8}, {am_rgb555, video_rgb555}, {am_rgb565, video_rgb565},
    {am_rgb24, video_rgb24}, {am_rgb32, video_rgb32}, {am_argb32, video_argb32},
    {guid(0x297c55af, 0xe209, 0x4cb3, {0xb7, 0x57, 0xc7, 0x6d, 0x6b, 0x9c, 0x88, 0xa8}), video_argb1555},
    {guid(0x6e6415e6, 0x5c24, 0x425f, {0x93, 0xcd, 0x80, 0x10, 0x2b, 0x3d, 0x1c, 0xca}), video_argb4444},
    {guid(0x2f8bb76d, 0xb644, 0x4550, {0xac, 0xf3, 0xd3, 0x0c, 0xaa, 0x65, 0xd5, 0xc5}), video_a2b10g10r10},
    {guid(0x576f7893, 0xbdf6, 0x48c4, {0x87, 0x5f, 0xae, 0x7b, 0x81, 0x83, 0x45, 0x67}), video_a2r10g10b10},
};
Guid from_directshow(const Guid& subtype) {
    for (const auto& [am, mf] : rgb_names) if (am == subtype) return mf;
    return subtype;
}
Guid to_directshow(const Guid& subtype) {
    for (const auto& [am, mf] : rgb_names) if (mf == subtype) return am;
    return subtype;
}

std::optional<PictureLayout> layout_of(Dword code) {
    using P = PictureLayout;
    switch (code) {
    case 118: return P{P::rgb, 1};                               // RGB1
    case fourcc('4', 'P', 'x', 'x'): return P{P::rgb, 4};        // RGB4
    case 41: case 50: case 28: return P{P::rgb, 8};              // P8, L8, A8
    case 23: case 24: case 25: case 26: case 80: case 81: return P{P::rgb, 16};
    case 20: return P{P::rgb, 24};
    case 21: case 22: case 31: case 32: case 35: return P{P::rgb, 32};
    case 113: return P{P::rgb, 64};
    case fourcc('A', 'Y', 'U', 'V'): case fourcc('Y', '4', '1', '0'): return P{P::packed, 32};
    case fourcc('Y', '4', '1', '6'): return P{P::packed, 64};
    case fourcc('Y', 'U', 'Y', '2'): case fourcc('U', 'Y', 'V', 'Y'): case fourcc('Y', 'V', 'Y', 'U'): return P{P::packed, 16};
    case fourcc('Y', '2', '1', '0'): case fourcc('Y', '2', '1', '6'): case fourcc('v', '4', '1', '0'): return P{P::packed, 32};
    case fourcc('Y', '4', '1', 'P'): return P{P::packed, 12};
    case fourcc('N', 'V', '1', '2'): case fourcc('4', '2', '0', 'O'): return P{P::semi, 8};
    case fourcc('P', '0', '1', '0'): case fourcc('P', '0', '1', '6'): return P{P::semi, 16};
    case fourcc('Y', 'V', '1', '2'): case fourcc('I', '4', '2', '0'): case fourcc('I', 'Y', 'U', 'V'):
    case fourcc('I', 'M', 'C', '2'): case fourcc('I', 'M', 'C', '4'): case fourcc('N', 'V', '1', '1'): return P{P::half, 8};
    case fourcc('I', 'M', 'C', '1'): case fourcc('I', 'M', 'C', '3'): return P{P::twice, 8};
    default: return {};
    }
}
// Bits of a pixel over all planes, as BITMAPINFOHEADER counts them.
Word bits_of(const PictureLayout& l) {
    return Word(l.kind == PictureLayout::semi || l.kind == PictureLayout::half ? l.bits * 3 / 2 : l.kind == PictureLayout::twice ? 16 : l.bits);
}
// Rows end where the chroma of a pixel pair needs them to only in a whole image.
Dword size_of(const PictureLayout& l, Dword code, Dword width, Dword height, bool whole) {
    const Va even = whole ? (Va(width) + 1) & ~Va(1) : width;
    switch (l.kind) {
    case PictureLayout::rgb: return Dword((Va(width) * l.bits + 31) / 32 * 4 * height);
    case PictureLayout::packed: return Dword((l.bits == 16 ? even : width) * l.bits / 8 * height);
    case PictureLayout::twice: return Dword(((Va(width) + 1) & ~Va(1)) * 2 * height);
    default:
        if (whole && code == fourcc('N', 'V', '1', '1')) return Dword(((Va(width) + 3) & ~Va(3)) * height * 3 / 2);
        return Dword(even * l.bits / 8 * height * 3 / 2);
    }
}

} // namespace

std::optional<PictureLayout> picture_layout(const Guid& subtype) {
    const auto name = from_directshow(subtype);
    return name == media_guid(first_dword(name)) ? layout_of(first_dword(name)) : std::nullopt;
}
std::optional<Dword> picture_size(const Guid& subtype, Dword width, Dword height) {
    const auto l = picture_layout(subtype);
    if (!l) return {};
    return size_of(*l, first_dword(from_directshow(subtype)), width, height, true);
}
std::optional<Dword> picture_stride(const Guid& subtype, Dword width) {
    const auto l = picture_layout(subtype);
    if (!l) return {};
    if (l->kind == PictureLayout::rgb) return (width * l->bits + 31) / 32 * 4;
    if (l->kind == PictureLayout::twice) return (width * 2 + 3) & ~3u;
    return width * l->bits / 8;
}

// Frames per second in use everywhere, and the times that stand for them.
struct UsualRate { Dword numerator, denominator; Time time; };
constexpr UsualRate usual_rates[] = {{60000, 1001, 166833}, {30000, 1001, 333667}, {24000, 1001, 417188}, {60, 1, 166667},
                                     {30, 1, 333333},       {50, 1, 200000},       {25, 1, 400000},       {24, 1, 416667}};
Time frame_time(Dword numerator, Dword denominator) {
    if (!numerator || !denominator) return 0;
    for (const auto& r : usual_rates) if (Va(numerator) * r.denominator == Va(denominator) * r.numerator) return r.time;
    return Time((10'000'000ull * denominator + numerator / 2) / numerator);
}
Va frame_rate(Time time) {
    if (time <= 0) return 0;
    for (const auto& r : usual_rates) if (std::abs(time - r.time) <= 30) return ratio(r.numerator, r.denominator);
    if (time > 100'000'000) return ratio(1, 10);
    const auto common = std::gcd(Time(10'000'000), time);
    return ratio(Dword(10'000'000 / common), Dword(time / common));
}

namespace {
// D3DFORMAT and DXGI_FORMAT. The first pair of a number is the one it maps to.
constexpr std::pair<Dword, Dword> format_pairs[] = {
    {116, 2}, {113, 10}, {36, 11}, {110, 13}, {115, 16}, {31, 24}, {32, 28}, {63, 31}, {112, 34}, {34, 35}, {64, 37}, {82, 40}, {114, 41},
    {75, 45}, {60, 51}, {111, 54}, {81, 56}, {50, 61}, {28, 65}, {23, 85}, {25, 86}, {26, 115}, {21, 87}, {22, 88}, {21, 29}, {21, 91}, {22, 93},
    {fourcc('D', 'X', 'T', '1'), 71}, {fourcc('D', 'X', 'T', '1'), 72}, {fourcc('D', 'X', 'T', '2'), 74}, {fourcc('D', 'X', 'T', '2'), 75},
    {fourcc('D', 'X', 'T', '4'), 77}, {fourcc('D', 'X', 'T', '4'), 78}, {fourcc('A', 'Y', 'U', 'V'), 100}, {fourcc('Y', '4', '1', '0'), 101},
    {fourcc('Y', '4', '1', '6'), 102}, {fourcc('N', 'V', '1', '2'), 103}, {fourcc('P', '0', '1', '0'), 104}, {fourcc('P', '0', '1', '6'), 105},
    {fourcc('4', '2', '0', 'O'), 106}, {fourcc('Y', 'U', 'Y', '2'), 107}, {fourcc('Y', '2', '1', '0'), 108}, {fourcc('Y', '2', '1', '6'), 109},
    {fourcc('N', 'V', '1', '1'), 110}, {fourcc('A', 'I', '4', '4'), 111}, {fourcc('I', 'A', '4', '4'), 112}, {41, 113}, {40, 114},
};
} // namespace
Dword dxgi_from_d3d9(Dword format) {
    for (const auto& [d9, dxgi] : format_pairs) if (d9 == format) return dxgi;
    return 0;
}
Dword d3d9_from_dxgi(Dword format) {
    for (const auto& [d9, dxgi] : format_pairs) if (dxgi == format) return d9;
    return 0;
}

// ---- Audio formats -----------------------------------------------------

namespace {

#pragma pack(push, 1)
struct Wave { Word tag, channels; Dword rate, average; Word align, bits, extra; };
struct WaveTail { Word valid; Dword mask; Guid subtype; };
struct AacTail { Word payload, profile, config; Word reserved1; Dword reserved2; };
#pragma pack(pop)
static_assert(sizeof(Wave) == 18 && sizeof(WaveTail) == 22 && sizeof(AacTail) == 12);

constexpr Word tag_extensible = 0xfffe, tag_aac = 0x1610;

Dword usual_mask(Dword channels) {
    constexpr Dword masks[] = {0, 4, 3, 7, 0x33, 0x37, 0x3f, 0x13f, 0x63f};
    return channels < std::size(masks) ? masks[channels] : 0;
}

template<class T> void append(std::vector<Byte>& out, const T& v) {
    const auto* p = reinterpret_cast<const Byte*>(&v);
    out.insert(out.end(), p, p + sizeof v);
}
template<class T> bool load(std::span<const Byte> in, T& out, std::size_t at = 0) {
    if (in.size() < at + sizeof(T)) return false;
    std::memcpy(&out, in.data() + at, sizeof(T));
    return true;
}
void set_unless_zero(Items& items, const Guid& key, Dword value) {
    if (value) items.set(key, Value(value));
}

} // namespace

std::vector<Byte> wave_format(const Items& type, bool extensible) {
    const auto subtype = type.id(mt_subtype).value_or(null_guid);
    const auto user = type.blob(mt_user_data) ? *type.blob(mt_user_data) : std::vector<Byte>{};
    const auto channels = type.u32(mt_channels, 0), bits = type.u32(mt_bits, 0);
    const bool tagged = subtype == media_guid(Word(first_dword(subtype))), aac = subtype == audio_aac || subtype == audio_raw_aac;
    const bool wide = extensible || !tagged || type.find(mt_samples_per_block) ||
                      (!aac && !type.u32(mt_prefer_wfx, 0) && (channels > 2 || type.find(mt_channel_mask) || type.find(mt_valid_bits)));
    Wave w{wide ? tag_extensible : Word(first_dword(subtype)), Word(channels), type.u32(mt_rate, 0), type.u32(mt_average_bytes, 0),
           Word(type.u32(mt_block_align, 0)), Word(bits), Word(user.size() + (wide ? sizeof(WaveTail) : 0))};
    std::vector<Byte> out;
    append(out, w);
    if (wide)
        append(out, WaveTail{Word(type.u32(mt_samples_per_block).value_or(type.u32(mt_valid_bits, 0))),
                             type.u32(mt_channel_mask).value_or(usual_mask(channels)), subtype});
    out.insert(out.end(), user.begin(), user.end());
    return out;
}

Items audio_type(std::span<const Byte> in) {
    Items items;
    Wave w{};
    if (!load(in, w)) std::memcpy(&w, in.data(), std::min<std::size_t>(in.size(), 16));
    auto extra = in.subspan(std::min(in.size(), sizeof w));
    extra = extra.first(std::min<std::size_t>(extra.size(), w.extra));
    items.set(mt_major_type, Value::id(major_audio));
    WaveTail tail;
    const bool wide = w.tag == tag_extensible && load(extra, tail);
    auto subtype = media_guid(w.tag);
    if (wide) {
        subtype = tail.subtype;
        extra = extra.subspan(sizeof tail);
    }
    items.set(mt_subtype, Value::id(subtype));
    if (wide) {
        set_unless_zero(items, mt_channel_mask, tail.mask);
        if (w.bits) set_unless_zero(items, mt_valid_bits, tail.valid);
    } else items.set(mt_prefer_wfx, Value(1));
    set_unless_zero(items, mt_channels, w.channels);
    set_unless_zero(items, mt_rate, w.rate);
    set_unless_zero(items, mt_average_bytes, w.average);
    set_unless_zero(items, mt_block_align, w.align);
    set_unless_zero(items, mt_bits, w.bits);
    if (subtype == audio_pcm || subtype == audio_float) items.set(mt_independent, Value(1));
    if (AacTail aac; !wide && subtype == audio_aac && load(extra, aac)) {
        items.set(mt_aac_payload, Value(aac.payload));
        items.set(mt_aac_profile, Value(aac.profile));
    }
    if (!extra.empty()) items.set(mt_user_data, Value::bytes({extra.begin(), extra.end()}));
    return items;
}

namespace {

// A guest WAVEFORMATEX of `size` bytes, all of it when zero.
Dword read_wave(Context& x, Va address, Dword size, Items& out) {
    if (!address || (size && size < sizeof(Wave))) return e_invalid_arg;
    const auto w = x.memory.read<Wave>(address);
    if (size && size < sizeof w + w.extra) return e_invalid_arg;
    if (w.tag == tag_aac && w.extra < sizeof(AacTail)) return e_invalid_arg;
    out = audio_type(read_array<Byte>(x.memory, address, sizeof w + w.extra));
    return s_ok;
}

// ---- Video structures --------------------------------------------------

struct Rect { Long left, top, right, bottom; };
struct Bitmap { Dword size; Long width, height; Word planes, bits; Dword compression, image; Long x_density, y_density; Dword used, important; };
struct VideoInfo { Rect source, target; Dword bitrate, errors; Time frame; };
struct VideoInfo2 : VideoInfo { Dword interlace, copy_protect, aspect_x, aspect_y, control, reserved; };
struct Mpeg2Tail { Dword start_time, header_size, profile, level, flags; };
struct Area { Word fraction_x; std::int16_t x; Word fraction_y; std::int16_t y; Long width, height; };
struct MfVideo {
    Dword size, reserved;
    Dword width, height, aspect_x, aspect_y, chroma, interlace, transfer, primaries, matrix, lighting, rate, scale, range;
    Area geometric, minimum, pan_scan;
    Va flags;
    Guid format;
    std::int64_t bitrate, errors;
    Dword key_spacing;
    Dword reserved2;
    Dword surface, palette_size; // the palette follows
};
static_assert(sizeof(Bitmap) == 40 && sizeof(VideoInfo) == 48 && sizeof(VideoInfo2) == 72 && sizeof(Mpeg2Tail) == 20 && sizeof(Area) == 16);
static_assert(sizeof(MfVideo) == 168 && offsetof(MfVideo, geometric) == 60 && offsetof(MfVideo, flags) == 112 && offsetof(MfVideo, format) == 120);
constexpr std::size_t mf_video_size = 176; // with one palette entry and its padding

enum : Va { pad_mask = 3, hint_mask = 0x1c, analog_protected = 0x20, digitally_protected = 0x40, pan_scan_enabled = 0x20000, bottom_up = 0x80000 };

Value area_value(const Area& a) {
    std::vector<Byte> bytes;
    append(bytes, a);
    return Value::bytes(std::move(bytes));
}
bool empty(const Area& a) { return !a.width || !a.height; }

// The two names a subtype may leave out; false when the bits name none.
bool rgb_of_bits(Word bits, Guid& out) {
    switch (bits) {
    case 1: out = video_rgb1; return true;
    case 4: out = video_rgb4; return true;
    case 8: out = video_rgb8; return true;
    case 16: out = video_rgb555; return true;
    case 24: out = video_rgb24; return true;
    case 32: out = video_rgb32; return true;
    default: return false;
    }
}

// What VIDEOINFOHEADER and VIDEOINFOHEADER2 share: the header is `head` bytes
// up to the bitmap, the bitmap may be longer than BITMAPINFOHEADER.
Dword video_items(Context& x, Va address, Dword head, Dword size, Dword tail, const Guid* subtype, Items& items) {
    if (!address || size < head + sizeof(Bitmap) + tail) return e_invalid_arg;
    const auto info = x.memory.read<VideoInfo>(address);
    const auto bitmap = x.memory.read<Bitmap>(address + head);
    if (bitmap.size > size - head) return e_invalid_arg;
    Guid type;
    if (subtype) type = from_directshow(*subtype);
    else if (!rgb_of_bits(bitmap.bits, type)) return e_invalid_arg;

    items.set(mt_major_type, Value::id(major_video));
    items.set(mt_subtype, Value::id(type));
    const auto layout = picture_layout(type);
    const auto width = Dword(bitmap.width), height = Dword(std::abs(bitmap.height));
    const bool sized = width && height;
    if (sized) {
        items.set(mt_frame_size, Value::u64(ratio(width, height)));
        items.set(mt_interlace, Value(2));
    }
    if (layout) {
        items.set(mt_independent, Value(1));
        items.set(mt_fixed_size, Value(1));
    }
    if (sized && layout) {
        const auto stride = Long(*picture_stride(type, width));
        // Monochrome pictures count from the bottom whatever the sign of the height.
        const bool up = layout->kind == PictureLayout::rgb && (bitmap.height > 0 || layout->bits == 1);
        items.set(mt_stride, Value(Dword(up ? -stride : stride)));
    }
    if (bitmap.image) items.set(mt_sample_size, Value(bitmap.image));
    else if (sized && layout) items.set(mt_sample_size, Value(*picture_size(type, width, height)));
    set_unless_zero(items, mt_bitrate, info.bitrate);
    set_unless_zero(items, mt_error_rate, info.errors);
    if (info.frame) items.set(mt_frame_rate, Value::u64(frame_rate(info.frame)));
    const auto& r = info.source;
    if (r.right > r.left && r.bottom > r.top && !(r.left == 0 && r.top == 0 && Dword(r.right) == width && Dword(r.bottom) == height)) {
        const Area area{0, std::int16_t(r.left), 0, std::int16_t(r.top), r.right - r.left, r.bottom - r.top};
        items.set(mt_minimum_aperture, area_value(area));
        items.set(mt_pan_scan_aperture, area_value(area));
        items.set(mt_pan_scan, Value(1));
    }
    if (tail) return s_ok; // MPEG types keep a sequence header instead
    const auto extra = bitmap.size > sizeof bitmap ? bitmap.size - Dword(sizeof bitmap) : 0;
    if (layout && layout->kind == PictureLayout::rgb && bitmap.bits <= 8 && bitmap.used) {
        const auto start = head + std::max<Dword>(bitmap.size, sizeof bitmap), bytes = 4 * std::min<Dword>(bitmap.used, 256);
        if (size - start < bytes) return e_media_type;
        items.set(mt_palette, Value::bytes(read_array<Byte>(x.memory, address + start, bytes)));
    } else if (extra) items.set(mt_user_data, Value::bytes(read_array<Byte>(x.memory, address + head + sizeof bitmap, extra)));
    return s_ok;
}

Dword from_video_info(Context& x, Va address, Dword size, const Guid* subtype, Items& items, Dword tail = 0) {
    const auto hr = video_items(x, address, sizeof(VideoInfo), size, tail, subtype, items);
    if (!hr && items.find(mt_frame_size)) items.set(mt_aspect, Value::u64(ratio(1, 1)));
    return hr;
}

enum : Dword { interlaced = 1, one_field = 2, first_field = 4, display_mask = 0xc0, bob_or_weave = 0x80 };
Dword from_video_info2(Context& x, Va address, Dword size, const Guid* subtype, Items& items, Dword tail = 0) {
    if (const auto hr = video_items(x, address, sizeof(VideoInfo2), size, tail, subtype, items)) return hr;
    const auto info = x.memory.read<VideoInfo2>(address);
    if (const auto frame = items.u64(mt_frame_size)) {
        const auto [width, height] = halves(*frame);
        if (info.aspect_x && info.aspect_y) {
            const auto a = Va(info.aspect_x) * height, b = Va(info.aspect_y) * width, common = std::gcd(a, b);
            items.set(mt_aspect, Value::u64(ratio(Dword(a / common), Dword(b / common))));
        }
        if (info.interlace & interlaced) {
            const bool upper = info.interlace & first_field;
            items.set(mt_interlace, Value((info.interlace & display_mask) == bob_or_weave ? 7u : info.interlace & one_field ? (upper ? 5u : 6u)
                                                                                                                            : (upper ? 3u : 4u)));
        }
    }
    if (info.control & 0x80) { // the color description of a DXVA_ExtendedFormat
        set_unless_zero(items, mt_chroma_siting, info.control >> 8 & 15);
        set_unless_zero(items, mt_nominal_range, info.control >> 12 & 7);
        set_unless_zero(items, mt_yuv_matrix, info.control >> 15 & 7);
        set_unless_zero(items, mt_lighting, info.control >> 18 & 15);
        set_unless_zero(items, mt_primaries, info.control >> 22 & 31);
        set_unless_zero(items, mt_transfer, info.control >> 27);
    }
    if (info.control & 6) items.set(mt_pad_control, Value(info.control & 2 ? 1u : 2u));
    if (info.copy_protect & 1) items.set(mt_drm_flags, Value(1));
    return s_ok;
}

Dword from_mpeg1(Context& x, Va address, Dword size, const Guid* subtype, Items& items) {
    constexpr Dword head = sizeof(VideoInfo) + sizeof(Bitmap);
    if (!subtype) return e_invalid_arg;
    if (const auto hr = from_video_info(x, address, size, subtype, items, 16)) return hr;
    set_unless_zero(items, mt_mpeg_start_time, x.memory.read<Dword>(address + head));
    if (const auto bytes = x.memory.read<Dword>(address + head + 4)) {
        if (bytes > size - head - 8) return e_invalid_arg;
        items.set(mt_sequence_header, Value::bytes(read_array<Byte>(x.memory, address + head + 8, bytes)));
    }
    return s_ok;
}
Dword from_mpeg2(Context& x, Va address, Dword size, const Guid* subtype, Items& items) {
    constexpr Dword head = sizeof(VideoInfo2) + sizeof(Bitmap);
    if (!subtype) return e_invalid_arg;
    if (const auto hr = from_video_info2(x, address, size, subtype, items, 24)) return hr;
    const auto tail = x.memory.read<Mpeg2Tail>(address + head);
    set_unless_zero(items, mt_mpeg_start_time, tail.start_time);
    set_unless_zero(items, mt_mpeg2_profile, tail.profile);
    set_unless_zero(items, mt_mpeg2_level, tail.level);
    set_unless_zero(items, mt_mpeg2_flags, tail.flags);
    if (tail.header_size) {
        if (tail.header_size > size - head - sizeof tail) return e_invalid_arg;
        items.set(mt_sequence_header, Value::bytes(read_array<Byte>(x.memory, address + head + sizeof tail, tail.header_size)));
    }
    return s_ok;
}

Dword from_mf_video(Context& x, Va address, Dword size, Items& items) {
    if (!address || size < mf_video_size) return e_invalid_arg;
    const auto f = x.memory.read<MfVideo>(address);
    if (f.size < mf_video_size || f.size > size) return e_invalid_arg;
    if (Long(f.width) < 0 || Long(f.height) < 0) return 0x80070216; // the size does not fit
    items.set(mt_major_type, Value::id(major_video));
    if (f.format != null_guid) items.set(mt_subtype, Value::id(f.format));
    const auto layout = picture_layout(f.format);
    const bool sized = f.width && f.height;
    if (sized) items.set(mt_frame_size, Value::u64(ratio(f.width, f.height)));
    if (f.aspect_x && f.aspect_y) items.set(mt_aspect, Value::u64(ratio(f.aspect_x, f.aspect_y)));
    if (f.rate && f.scale) items.set(mt_frame_rate, Value::u64(ratio(f.rate, f.scale)));
    set_unless_zero(items, mt_chroma_siting, f.chroma);
    set_unless_zero(items, mt_interlace, f.interlace);
    set_unless_zero(items, mt_transfer, f.transfer);
    set_unless_zero(items, mt_primaries, f.primaries);
    set_unless_zero(items, mt_yuv_matrix, f.matrix);
    set_unless_zero(items, mt_lighting, f.lighting);
    set_unless_zero(items, mt_nominal_range, f.range);
    if (!empty(f.geometric)) items.set(mt_geometric_aperture, area_value(f.geometric));
    if (!empty(f.minimum)) items.set(mt_minimum_aperture, area_value(f.minimum));
    if (!empty(f.pan_scan)) items.set(mt_pan_scan_aperture, area_value(f.pan_scan));
    if (f.flags & pan_scan_enabled) items.set(mt_pan_scan, Value(1));
    set_unless_zero(items, mt_pad_control, Dword(f.flags & pad_mask));
    set_unless_zero(items, mt_content_hint, Dword(f.flags & hint_mask) >> 2);
    set_unless_zero(items, mt_drm_flags, f.flags & digitally_protected ? 2 : f.flags & analog_protected ? 1 : 0);
    set_unless_zero(items, mt_bitrate, Dword(f.bitrate));
    set_unless_zero(items, mt_error_rate, Dword(f.errors));
    set_unless_zero(items, mt_keyframe_spacing, f.key_spacing);
    if (layout) {
        items.set(mt_independent, Value(1));
        items.set(mt_fixed_size, Value(1));
        if (sized) {
            // Two planes that share a stride need an even one.
            const auto stride = *picture_stride(f.format, layout->kind == PictureLayout::semi ? (f.width + 1) & ~1u : f.width);
            const bool up = layout->kind == PictureLayout::rgb && f.flags & bottom_up;
            items.set(mt_stride, Value(up ? 0 - stride : stride));
            items.set(mt_sample_size, Value(*picture_size(f.format, f.width, f.height)));
        }
    }
    // One palette entry belongs to the structure itself.
    auto start = Dword(mf_video_size);
    if (f.palette_size) {
        start = Dword(sizeof(MfVideo)) + 4 * (f.palette_size + 1);
        if (f.palette_size > 256 || f.size < start) return e_invalid_arg;
        items.set(mt_palette, Value::bytes(read_array<Byte>(x.memory, address + sizeof(MfVideo), 4 * f.palette_size)));
    }
    if (f.size > start) items.set(mt_user_data, Value::bytes(read_array<Byte>(x.memory, address + start, f.size - start)));
    return s_ok;
}

std::vector<Byte> to_mf_video(const Items& type) {
    const auto area = [&](const Guid& key) {
        Area a{};
        if (const auto* b = type.blob(key)) load(*b, a);
        return a;
    };
    MfVideo f{};
    std::tie(f.width, f.height) = halves(type.u64(mt_frame_size).value_or(0));
    std::tie(f.aspect_x, f.aspect_y) = halves(type.u64(mt_aspect).value_or(0));
    std::tie(f.rate, f.scale) = halves(type.u64(mt_frame_rate).value_or(0));
    f.chroma = type.u32(mt_chroma_siting, 0);
    f.interlace = type.u32(mt_interlace, 0);
    f.transfer = type.u32(mt_transfer, 0);
    f.primaries = type.u32(mt_primaries, 0);
    f.matrix = type.u32(mt_yuv_matrix, 0);
    f.lighting = type.u32(mt_lighting, 0);
    f.range = type.u32(mt_nominal_range, 0);
    f.geometric = area(mt_geometric_aperture);
    f.minimum = area(mt_minimum_aperture);
    f.pan_scan = area(mt_pan_scan_aperture);
    f.format = type.id(mt_subtype).value_or(null_guid);
    f.flags = (type.u32(mt_pad_control, 0) & pad_mask) | (Va(type.u32(mt_content_hint, 0)) << 2 & hint_mask);
    if (type.u32(mt_pan_scan, 0)) f.flags |= pan_scan_enabled;
    if (const auto drm = type.u32(mt_drm_flags, 0)) f.flags |= drm & 2 ? digitally_protected : analog_protected;
    if (Long(type.u32(mt_stride, 0)) < 0) f.flags |= bottom_up;
    f.bitrate = type.u32(mt_bitrate, 0);
    f.errors = type.u32(mt_error_rate, 0);
    f.key_spacing = type.u32(mt_keyframe_spacing, 0);
    f.surface = first_dword(f.format);
    const auto* palette = type.blob(mt_palette);
    const auto* user = type.blob(mt_user_data);
    if (palette) f.palette_size = Dword(palette->size() / 4);
    const auto start = palette ? sizeof f + 4 * (f.palette_size + 1) : mf_video_size;
    f.size = Dword(start + (user ? user->size() : 0));
    std::vector<Byte> out(f.size);
    std::memcpy(out.data(), &f, sizeof f);
    if (palette) std::memcpy(out.data() + sizeof f, palette->data(), 4 * f.palette_size);
    if (user && !user->empty()) std::memcpy(out.data() + start, user->data(), user->size());
    return out;
}

// ---- AM_MEDIA_TYPE -----------------------------------------------------

struct AmType {
    Guid major, subtype;
    Dword fixed, temporal, sample_size;
    Guid format;
    Dword reserved;
    Va unknown;
    Dword format_size, reserved2;
    Va data;
};
static_assert(sizeof(AmType) == 88 && offsetof(AmType, unknown) == 64);

constexpr Guid representation_am = guid(0xe2e42ad2, 0x132c, 0x491e, {0xa2, 0x68, 0x3c, 0x7c, 0x2d, 0xca, 0x18, 0x1f});

Dword from_am(Context& x, Va address, Items& items) {
    if (!address) return e_pointer;
    const auto am = x.memory.read<AmType>(address);
    const auto subtype = from_directshow(am.subtype);
    Dword hr = s_ok;
    if (am.format == format_wave) hr = read_wave(x, am.data, am.format_size, items);
    else if (am.format == format_video) hr = from_video_info(x, am.data, am.format_size, &subtype, items);
    else if (am.format == format_video2) hr = from_video_info2(x, am.data, am.format_size, &subtype, items);
    else if (am.format == format_mpeg1) hr = from_mpeg1(x, am.data, am.format_size, &subtype, items);
    else if (am.format == format_mpeg2) hr = from_mpeg2(x, am.data, am.format_size, &subtype, items);
    else if (am.format == format_mf_video) hr = from_mf_video(x, am.data, am.format_size, items);
    if (hr) return hr;
    items.set(mt_major_type, Value::id(am.major));
    items.set(mt_subtype, Value::id(subtype));
    items.set(mt_am_format, Value::id(am.format));
    if (!am.temporal) items.set(mt_independent, Value(1));
    if (am.fixed) items.set(mt_fixed_size, Value(1));
    if (am.sample_size && !items.find(mt_sample_size)) items.set(mt_sample_size, Value(am.sample_size));
    return s_ok;
}

// The video blocks of DirectShow for a type.
std::vector<Byte> to_video_info(const Items& type, const Guid& format) {
    const bool second = format == format_video2 || format == format_mpeg2, mpeg = format == format_mpeg1 || format == format_mpeg2;
    const auto subtype = *type.id(mt_subtype);
    const auto layout = picture_layout(subtype);
    const auto frame = type.u64(mt_frame_size);
    const auto [width, height] = halves(frame.value_or(0));

    VideoInfo2 info{};
    info.bitrate = type.u32(mt_bitrate, 0);
    info.errors = type.u32(mt_error_rate, 0);
    if (const auto rate = type.u64(mt_frame_rate)) info.frame = frame_time(halves(*rate).first, halves(*rate).second);
    Bitmap bitmap{sizeof(Bitmap), Long(width), Long(height), 1, layout ? bits_of(*layout) : Word(0), 0, 0, 0, 0, 0, 0};
    if (layout && layout->kind == PictureLayout::rgb) bitmap.compression = subtype == video_rgb565 ? 3 : 0;
    else if (format != format_mpeg1) bitmap.compression = first_dword(subtype);
    if (layout) {
        if (const auto stride = Long(type.u32(mt_stride, 0))) {
            const auto wide = Long(Dword(std::abs(stride)) * 8 / std::max(layout->bits, 1u));
            if (frame && Dword(std::abs(stride)) != *picture_stride(subtype, width)) {
                info.source = info.target = {0, 0, Long(width), Long(height)};
                bitmap.width = wide;
            }
            if (layout->kind == PictureLayout::rgb && stride > 0) bitmap.height = -bitmap.height;
        }
        bitmap.image = frame ? *picture_size(subtype, Dword(bitmap.width), height) : type.u32(mt_sample_size, 0);
    } else bitmap.image = type.u32(mt_sample_size, 0);

    if (second) {
        if (const auto aspect = type.u64(mt_aspect); aspect && frame) {
            const auto [x, y] = halves(*aspect);
            const auto a = Va(x) * width, b = Va(y) * height, common = std::max<Va>(std::gcd(a, b), 1);
            info.aspect_x = Dword(a / common);
            info.aspect_y = Dword(b / common);
        }
        switch (type.u32(mt_interlace, 0)) {
        case 3: info.interlace = interlaced | first_field; break;
        case 4: info.interlace = interlaced; break;
        case 5: info.interlace = interlaced | one_field | first_field; break;
        case 6: info.interlace = interlaced | one_field; break;
        case 7: info.interlace = interlaced | bob_or_weave; break;
        default: break;
        }
        const auto color = (type.u32(mt_chroma_siting, 0) & 15) << 8 | (type.u32(mt_nominal_range, 0) & 7) << 12 | (type.u32(mt_yuv_matrix, 0) & 7) << 15 |
                           (type.u32(mt_lighting, 0) & 15) << 18 | (type.u32(mt_primaries, 0) & 31) << 22 | type.u32(mt_transfer, 0) << 27;
        if (color) info.control = color | 0x81;
        if (const auto pad = type.u32(mt_pad_control, 0)) info.control |= 1 | (pad == 1 ? 2 : 4);
        if (type.u32(mt_drm_flags, 0)) info.copy_protect = 1;
    }

    std::vector<Byte> out;
    const auto* user = type.blob(mt_user_data);
    const auto* palette = type.blob(mt_palette);
    if (!mpeg && user) bitmap.size += Dword(user->size());
    if (format == format_mpeg1) bitmap.size = 0;
    if (!mpeg && palette) bitmap.used = Dword(palette->size() / 4);
    if (second) append(out, info);
    else append(out, static_cast<const VideoInfo&>(info));
    append(out, bitmap);
    if (mpeg) {
        const auto* header = type.blob(mt_sequence_header);
        const Dword bytes = header ? Dword(header->size()) : 0;
        append(out, type.u32(mt_mpeg_start_time, 0));
        append(out, bytes);
        if (second) {
            append(out, type.u32(mt_mpeg2_profile, 0));
            append(out, type.u32(mt_mpeg2_level, 0));
            append(out, type.u32(mt_mpeg2_flags, 0));
        }
        const auto at = out.size();
        out.resize((second ? 136 : 104) + bytes);
        if (header) std::ranges::copy(*header, out.begin() + std::ptrdiff_t(at));
        return out;
    }
    if (user) out.insert(out.end(), user->begin(), user->end());
    if (palette) out.insert(out.end(), palette->begin(), palette->end());
    return out;
}

Dword to_am(Context& x, const Items& type, Guid format, AmType& am) {
    const auto major = type.id(mt_major_type), subtype = type.id(mt_subtype);
    if (!major || !subtype) return e_no_attribute;
    am = {};
    am.major = *major;
    am.subtype = *subtype;
    am.fixed = type.u32(mt_fixed_size, 0) != 0;
    am.temporal = !type.u32(mt_independent, 0);
    am.sample_size = type.u32(mt_sample_size, 0);
    if (format == representation_am) return s_ok; // carries no block

    std::vector<Byte> block;
    if (*major == major_audio) {
        if (format == null_guid) format = format_wave;
        if (format != format_wave) return e_invalid_arg;
        block = wave_format(type);
    } else if (*major == major_video) {
        if (format == null_guid)
            format = *subtype == video_mpeg1_packet || *subtype == video_mpeg1 ? format_mpeg1 : *subtype == video_mpeg2 ? format_mpeg2 : format_video;
        if (format == format_mf_video) block = to_mf_video(type);
        else if (format == format_video || format == format_video2 || format == format_mpeg1 || format == format_mpeg2) {
            block = to_video_info(type, format);
            am.subtype = to_directshow(*subtype);
            if (picture_layout(*subtype)) {
                am.fixed = 1;
                am.temporal = 0;
            }
        } else return e_invalid_arg;
    } else return e_invalid_arg;
    am.format = format;
    am.format_size = Dword(block.size());
    am.data = x.task_alloc(block.size());
    x.memory.write(am.data, block.data(), block.size());
    return s_ok;
}

// ---- IMFMediaType ------------------------------------------------------

Dword representation(Context& x, const Items& type, const Guid& id, Va out) {
    if (!out) return e_pointer;
    const auto major = type.id(mt_major_type);
    auto format = id;
    if (id == representation_am) format = null_guid;
    else if (id == null_guid) return e_representation;
    else if (id == format_wave) { if (major && *major != major_audio) return e_representation; }
    else if (id != format_video && id != format_video2 && id != format_mf_video && id != format_mpeg1 && id != format_mpeg2) return e_representation;
    AmType am;
    if (const auto hr = to_am(x, type, format, am)) return hr;
    const auto p = x.task_alloc(sizeof am);
    x.memory.write(p, am);
    x.memory.write(out, p);
    return s_ok;
}

constexpr Method type_methods[] = {MEDIA_METHOD(MediaType, GetMajorType), MEDIA_METHOD(MediaType, IsCompressedFormat), MEDIA_METHOD(MediaType, IsEqual),
                                   MEDIA_METHOD(MediaType, GetRepresentation), MEDIA_METHOD(MediaType, FreeRepresentation)};
constexpr Method video_methods[] = {MEDIA_METHOD(MediaType, GetVideoFormat), MEDIA_METHOD(MediaType, GetVideoRepresentation)};
constexpr Method audio_methods[] = {MEDIA_METHOD(MediaType, GetAudioFormat)};

} // namespace

extern const Interface media_type_type{"IMFMediaType", iid_media_type, &attributes_type, type_methods};
namespace {
const Interface video_type_type{"IMFVideoMediaType", iid_video_media_type, &media_type_type, video_methods};
const Interface audio_type_type{"IMFAudioMediaType", iid_audio_media_type, &media_type_type, audio_methods};
} // namespace

Dword video_type(Context& x, std::vector<Byte> info, Items& items) {
    if (info.size() < sizeof(VideoInfo) + sizeof(Bitmap)) return e_invalid_arg;
    Bitmap bitmap;
    std::memcpy(&bitmap, info.data() + sizeof(VideoInfo), sizeof bitmap);
    const bool rgb = !bitmap.compression || bitmap.compression == 3; // BI_BITFIELDS
    if (!rgb) {
        // What follows the header belongs to it, whatever its size field says.
        bitmap.size = Dword(info.size() - sizeof(VideoInfo));
        std::memcpy(info.data() + sizeof(VideoInfo), &bitmap, sizeof bitmap);
    }
    const Scratch s(x, info.size());
    x.memory.write(s, info.data(), info.size());
    const auto subtype = media_guid(bitmap.compression);
    return from_video_info(x, s, Dword(info.size()), rgb ? nullptr : &subtype, items);
}

std::vector<const Interface*> MediaType::interfaces() const { return {&media_type_type, &video_type_type, &audio_type_type}; }
bool MediaType::offers(const Interface& type) const {
    if (&type == &video_type_type) return items.id(mt_major_type) == major_video;
    if (&type == &audio_type_type) return items.id(mt_major_type) == major_audio;
    return true;
}
void MediaType::closing(Context&) {
    format_.reset();
    items.list.clear();
}

std::shared_ptr<MediaType> make_media_type(Context& x, Items items) {
    auto type = x.core.make<MediaType>();
    type->items = std::move(items);
    return type;
}

Dword compare_types(const Items& a, const Items& b) {
    enum : Dword { major = 1, format = 2, data = 4, user = 8 };
    const auto same = [&](const Guid& key) {
        const auto *p = a.find(key), *q = b.find(key);
        return !p == !q && (!p || *p == *q);
    };
    Dword flags = 0;
    if (same(mt_major_type)) flags |= major;
    if (same(mt_subtype)) flags |= format;
    if (same(mt_user_data)) flags |= user;
    if (std::ranges::all_of(a.list, [&](const auto& i) {
            const auto* v = b.find(i.first);
            return !v || *v == i.second;
        }))
        flags |= data;
    return flags;
}

Va MediaType::GetMajorType(Context& x) {
    const auto* v = items.find(mt_major_type);
    if (!v) return e_no_attribute;
    if (v->type != vt_clsid) return e_value_type;
    return x.put(1, v->guid) ? s_ok : e_pointer;
}
Va MediaType::IsCompressedFormat(Context& x) {
    return x.put(1, Dword(!items.u32(mt_independent, 0))) ? s_ok : e_pointer;
}
Va MediaType::IsEqual(Context& x) {
    x.put(2, Dword(0));
    if (!x.arg(1)) return e_invalid_arg;
    const auto other = read_items(x, x.arg(1));
    if (!items.find(mt_major_type) || !other.find(mt_major_type)) return e_invalid_arg;
    const auto flags = compare_types(items, other);
    x.put(2, flags);
    return flags == 15 ? s_ok : s_false;
}
Va MediaType::GetRepresentation(Context& x) { return representation(x, items, x.id(1), x.arg(2)); }
Va MediaType::GetVideoRepresentation(Context& x) {
    auto type = items.copy(x);
    if (x.i32(3)) type.set(mt_stride, Value(x.u32(3)));
    return representation(x, type, x.id(1), x.arg(2));
}
Va MediaType::FreeRepresentation(Context& x) {
    if (const auto p = x.arg(2)) {
        x.task_free(x.memory.read<Va>(p + offsetof(AmType, data)));
        x.task_free(p);
    }
    return s_ok;
}

namespace {
Va keep(Context& x, std::optional<Scratch>& slot, const std::vector<Byte>& bytes) {
    slot.emplace(x, bytes.size());
    x.memory.write(*slot, bytes.data(), bytes.size());
    return *slot;
}
} // namespace
Va MediaType::GetVideoFormat(Context& x) { return keep(x, format_, to_mf_video(items)); }
Va MediaType::GetAudioFormat(Context& x) { return keep(x, format_, wave_format(items)); }

// ---- Exports -----------------------------------------------------------

namespace {

Va create_type(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    return x.give(x.arg(0), make_media_type(x), media_type_type);
}
Va create_video_type_from_subtype(Context& x) {
    if (!x.arg(1)) return e_pointer;
    Items items;
    items.set(mt_major_type, Value::id(major_video));
    items.set(mt_subtype, Value::id(x.id(0)));
    return x.give(x.arg(1), make_media_type(x, std::move(items)), video_type_type);
}
Va create_audio_type(Context& x) {
    Items items;
    if (const auto hr = read_wave(x, x.arg(0), 0, items)) return hr;
    return x.give(x.arg(1), make_media_type(x, std::move(items)), audio_type_type);
}
Va create_video_type(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    Items items;
    if (const auto hr = from_mf_video(x, x.arg(0), x.memory.read<Dword>(x.arg(0)), items)) return hr;
    return x.give(x.arg(1), make_media_type(x, std::move(items)), video_type_type);
}

Va init_from_wave(Context& x) {
    Items items;
    if (!x.arg(0)) return e_invalid_arg;
    if (const auto hr = read_wave(x, x.arg(1), x.u32(2), items)) return hr;
    store_items(x, x.arg(0), items);
    return s_ok;
}
Va wave_from_type(Context& x) {
    const auto type = read_items(x, x.arg(0));
    if (!type.id(mt_major_type) || !type.id(mt_subtype)) return e_no_attribute;
    if (type.id(mt_major_type) != major_audio) return e_invalid_arg;
    const auto bytes = wave_format(type, x.u32(3) == 1);
    const auto p = x.task_alloc(bytes.size());
    x.memory.write(p, bytes.data(), bytes.size());
    x.put(1, p);
    x.put(2, Dword(bytes.size()));
    return s_ok;
}

using FromBlock = Dword (*)(Context&, Va, Dword, const Guid*, Items&);
Dword init_from_block(Context& x, FromBlock read) {
    if (!x.arg(0)) return e_invalid_arg;
    Items items;
    std::optional<Guid> subtype;
    if (x.arg(3)) subtype = x.id(3);
    if (const auto hr = read(x, x.arg(1), x.u32(2), subtype ? &*subtype : nullptr, items)) return hr;
    store_items(x, x.arg(0), items);
    return s_ok;
}
Va init_from_info(Context& x) {
    return init_from_block(x, [](Context& c, Va p, Dword n, const Guid* g, Items& i) { return from_video_info(c, p, n, g, i); });
}
Va init_from_info2(Context& x) {
    return init_from_block(x, [](Context& c, Va p, Dword n, const Guid* g, Items& i) { return from_video_info2(c, p, n, g, i); });
}
Va init_from_mpeg1(Context& x) { return init_from_block(x, from_mpeg1); }
Va init_from_mpeg2(Context& x) { return init_from_block(x, from_mpeg2); }
Va init_from_mf_video(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    Items items;
    if (const auto hr = from_mf_video(x, x.arg(1), x.u32(2), items)) return hr;
    store_items(x, x.arg(0), items);
    return s_ok;
}

// The two constructors that take a header, an aspect ratio and flags.
Va create_from_info(Context& x) {
    if (!x.arg(0) || x.u32(1) < sizeof(VideoInfo) + sizeof(Bitmap)) return e_invalid_arg;
    std::optional<Guid> subtype;
    if (x.arg(6)) subtype = x.id(6);
    Items items;
    if (const auto hr = from_video_info(x, x.arg(0), x.u32(1), subtype ? &*subtype : nullptr, items)) return hr;
    if (!items.find(mt_frame_size)) return e_invalid_arg;
    items.erase(mt_aspect);
    if (x.u32(2) && x.u32(3)) items.set(mt_aspect, Value::u64(ratio(x.u32(2), x.u32(3))));
    if (x.u32(4)) items.set(mt_interlace, Value(x.u32(4)));
    const auto flags = x.arg(5);
    set_unless_zero(items, mt_drm_flags, flags & digitally_protected ? 2 : flags & analog_protected ? 1 : 0);
    set_unless_zero(items, mt_pad_control, Dword(flags & pad_mask));
    set_unless_zero(items, mt_content_hint, Dword(flags & hint_mask) >> 2);
    return x.give(x.arg(7), make_media_type(x, std::move(items)), video_type_type);
}
Va create_from_info2(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    std::optional<Guid> subtype;
    if (x.arg(4)) subtype = x.id(4);
    Items items;
    if (const auto hr = from_video_info2(x, x.arg(0), x.u32(1), subtype ? &*subtype : nullptr, items)) return hr;
    if (!items.find(mt_frame_size)) return e_invalid_arg;
    const auto flags = x.arg(2);
    set_unless_zero(items, mt_drm_flags, flags & digitally_protected ? 2 : flags & analog_protected ? 1 : 0);
    return x.give(x.arg(5), make_media_type(x, std::move(items)), video_type_type);
}

Va init_from_am(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    Items items;
    if (const auto hr = from_am(x, x.arg(1), items)) return hr;
    store_items(x, x.arg(0), items);
    return s_ok;
}
Va init_am(Context& x) {
    AmType am;
    if (!x.arg(2)) return e_pointer;
    if (const auto hr = to_am(x, read_items(x, x.arg(0)), x.id(1), am)) return hr;
    x.put(2, am);
    return s_ok;
}
Va create_am(Context& x) {
    AmType am;
    if (!x.arg(2)) return e_pointer;
    if (const auto hr = to_am(x, read_items(x, x.arg(0)), x.id(1), am)) return hr;
    const auto p = x.task_alloc(sizeof am);
    x.memory.write(p, am);
    x.put(2, p);
    return s_ok;
}
Va type_from_representation(Context& x) {
    const auto id = x.id(0);
    if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
    if (id != representation_am) return e_representation;
    Items items;
    if (const auto hr = from_am(x, x.arg(1), items)) return hr;
    return x.give(x.arg(2), make_media_type(x, std::move(items)), media_type_type);
}

Va mf_video_from_type(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_invalid_arg;
    const auto bytes = to_mf_video(read_items(x, x.arg(0)));
    const auto p = x.task_alloc(bytes.size());
    x.memory.write(p, bytes.data(), bytes.size());
    x.put(1, p);
    x.put(2, Dword(bytes.size()));
    return s_ok;
}
Va init_rgb_format(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    const auto width = x.u32(1), height = x.u32(2), format = x.u32(3) ? x.u32(3) : 22;
    MfVideo f{};
    f.size = mf_video_size;
    f.width = width;
    f.height = height;
    f.aspect_x = f.aspect_y = 1;
    f.interlace = 2;
    f.transfer = format == 20 || format == 21 || format == 22 || format == 23 || format == 24 || format == 31 || format == 35 || format == 41 ? 7 : 1;
    f.primaries = 2;
    f.lighting = 3;
    f.rate = 60;
    f.scale = 1;
    f.range = 1;
    f.geometric = f.minimum = {0, 0, 0, 0, Long(width), Long(height)};
    f.format = media_guid(format);
    f.surface = format;
    x.put(0, f);
    return s_ok;
}

Va image_size(Context& x) {
    const auto size = picture_size(x.id(0), x.u32(1), x.u32(2));
    if (!x.put(3, size.value_or(0))) return e_pointer;
    return size ? s_ok : e_invalid_arg;
}
Va bitmap_image_size(Context& x) {
    if (!x.arg(0) || x.u32(1) < sizeof(Bitmap)) return e_invalid_arg;
    const auto bitmap = x.memory.read<Bitmap>(x.arg(0));
    Guid subtype = media_guid(bitmap.compression);
    if (bitmap.compression == 0 && !rgb_of_bits(bitmap.bits, subtype)) return e_invalid_arg;
    if (bitmap.compression == 3) subtype = bitmap.bits == 16 ? video_rgb565 : video_rgb32;
    const auto size = picture_size(subtype, Dword(bitmap.width), Dword(std::abs(bitmap.height)));
    x.put(3, Dword(size.has_value()));
    return x.put(2, size.value_or(bitmap.image)) ? s_ok : e_pointer;
}
Va plane_size(Context& x) {
    const auto l = layout_of(x.u32(0));
    return x.put(3, l ? size_of(*l, x.u32(0), x.u32(1), x.u32(2), false) : 0) ? s_ok : e_pointer;
}
Va stride_for_format(Context& x) {
    const auto subtype = media_guid(x.u32(0));
    const auto stride = picture_stride(subtype, x.u32(1));
    if (!stride) return e_media_type;
    x.put(2, picture_layout(subtype)->kind == PictureLayout::rgb ? 0 - *stride : *stride);
    return s_ok;
}

// D3D9's color description of a surface, and back.
Va color_from_dxva(Context& x) {
    const auto v = x.u32(1);
    auto f = x.memory.read<MfVideo>(x.arg(0));
    constexpr Dword interlace[] = {0, 0, 2, 3, 4, 5, 6, 0};
    f.interlace = interlace[v & 7];
    f.chroma = v >> 8 & 15;
    f.range = v >> 12 & 7;
    f.matrix = v >> 15 & 7;
    f.lighting = v >> 18 & 15;
    f.primaries = v >> 22 & 31;
    f.transfer = v >> 27;
    x.put(0, f);
    return s_ok;
}
Va color_to_dxva(Context& x) {
    const auto f = x.memory.read<MfVideo>(x.arg(1));
    const Dword sample = f.interlace >= 2 && f.interlace <= 6 ? f.interlace : 0;
    x.put(0, sample | (f.chroma & 15) << 8 | (f.range & 7) << 12 | (f.matrix & 7) << 15 | (f.lighting & 15) << 18 | (f.primaries & 31) << 22 | f.transfer << 27);
    return s_ok;
}

Va compare_partial(Context& x) {
    const auto full = read_items(x, x.arg(0)), partial = read_items(x, x.arg(1));
    const auto major = full.id(mt_major_type), wanted = partial.id(mt_major_type);
    if (!major || !wanted || *major != *wanted) return 0;
    const auto subtype = partial.id(mt_subtype);
    return !subtype || subtype == full.id(mt_subtype);
}

Va to_frame_rate(Context& x) {
    const auto [n, d] = halves(frame_rate(Time(x.arg(0))));
    x.put(1, n);
    x.put(2, d);
    return s_ok;
}
Va to_frame_time(Context& x) {
    return x.put(2, frame_time(x.u32(0), x.u32(1))) ? s_ok : e_pointer;
}
Va map_to_dxgi(Context& x) { return dxgi_from_d3d9(x.u32(0)); }
Va map_from_dxgi(Context& x) { return d3d9_from_dxgi(x.u32(0)); }

// (a * b + d) / c
Va mul_div(Context& x) {
    constexpr auto most = std::numeric_limits<std::int64_t>::max();
    const auto c = std::int64_t(x.arg(2));
    if (!c) return Va(most);
    const auto r = (__int128(std::int64_t(x.arg(0))) * std::int64_t(x.arg(1)) + std::int64_t(x.arg(3))) / c;
    if (r > most) return Va(most);
    if (r < -__int128(most) - 1) return Va(most) + 1;
    return Va(std::int64_t(r));
}

Va heap_alloc(Context& x) { return x.kernel("HeapAlloc", x.kernel("GetProcessHeap"), x.arg(1), x.arg(0)); }
Va heap_free(Context& x) {
    if (x.arg(0)) x.kernel("HeapFree", x.kernel("GetProcessHeap"), 0, x.arg(0));
    return 0;
}

constexpr Name plat = "mfplat.dll";
constexpr Export exports[] = {
    {plat, "MFCreateMediaType", create_type},
    {plat, "MFCreateVideoMediaTypeFromSubtype", create_video_type_from_subtype},
    {plat, "MFCreateAudioMediaType", create_audio_type},
    {plat, "MFCreateVideoMediaType", create_video_type},
    {plat, "MFCreateVideoMediaTypeFromVideoInfoHeader", create_from_info},
    {plat, "MFCreateVideoMediaTypeFromVideoInfoHeader2", create_from_info2},
    {plat, "MFInitMediaTypeFromWaveFormatEx", init_from_wave},
    {plat, "MFCreateWaveFormatExFromMFMediaType", wave_from_type},
    {plat, "MFInitMediaTypeFromVideoInfoHeader", init_from_info},
    {plat, "MFInitMediaTypeFromVideoInfoHeader2", init_from_info2},
    {plat, "MFInitMediaTypeFromMPEG1VideoInfo", init_from_mpeg1},
    {plat, "MFInitMediaTypeFromMPEG2VideoInfo", init_from_mpeg2},
    {plat, "MFInitMediaTypeFromMFVideoFormat", init_from_mf_video},
    {plat, "MFCreateMFVideoFormatFromMFMediaType", mf_video_from_type},
    {plat, "MFInitVideoFormat_RGB", init_rgb_format},
    {plat, "MFInitMediaTypeFromAMMediaType", init_from_am},
    {plat, "MFInitAMMediaTypeFromMFMediaType", init_am},
    {plat, "MFCreateAMMediaTypeFromMFMediaType", create_am},
    {plat, "MFCreateMediaTypeFromRepresentation", type_from_representation},
    {plat, "MFCompareFullToPartialMediaType", compare_partial},
    {plat, "MFCalculateImageSize", image_size},
    {plat, "MFCalculateBitmapImageSize", bitmap_image_size},
    {plat, "MFGetPlaneSize", plane_size},
    {plat, "MFGetStrideForBitmapInfoHeader", stride_for_format},
    {plat, "MFConvertColorInfoFromDXVA", color_from_dxva},
    {plat, "MFConvertColorInfoToDXVA", color_to_dxva},
    {plat, "MFAverageTimePerFrameToFrameRate", to_frame_rate},
    {plat, "MFFrameRateToAverageTimePerFrame", to_frame_time},
    {plat, "MFMapDX9FormatToDXGIFormat", map_to_dxgi},
    {plat, "MFMapDXGIFormatToDX9Format", map_from_dxgi},
    {plat, "MFllMulDiv", mul_div},
    {plat, "MFHeapAlloc", heap_alloc},
    {plat, "MFHeapFree", heap_free},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_type_exports() { return mf::exports; }
} // namespace transmute::win64::media
