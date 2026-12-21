#include "win64/gui/metafiles.hpp"

#include <algorithm>
#include <cstring>

namespace transmute::win64::metafiles {
namespace {

using Word = std::uint32_t;
using Half = std::uint16_t;

template<class T>
void put(Bytes& out, std::size_t at, T value) {
    if (out.size() < at + sizeof(T)) out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &value, sizeof(T));
}
template<class T>
void append(Bytes& out, T value) { put(out, out.size(), value); }

template<class T>
std::optional<T> get(std::span<const std::uint8_t> in, std::size_t at) {
    if (at + sizeof(T) > in.size()) return std::nullopt;
    T value;
    std::memcpy(&value, in.data() + at, sizeof(T));
    return value;
}

constexpr Word emr_header = 1, emr_eof = 14, emr_stretchdibits = 81;
constexpr Word emf_signature = 0x464d4520;

// Records that change only state the raster transfers do not consult.
bool emf_state(Word type) {
    switch (type) {
    case 18: case 19: case 20: case 21: case 22: case 24: case 25: // modes and colours
    case 33: case 34: case 70: case 98: case 115:                   // save, restore, comment, ICM, layout
        return true;
    default: return false;
    }
}
bool wmf_state(Half function) {
    switch (function) {
    case 0x0102: case 0x0104: case 0x0106: case 0x0107: case 0x012e: // bk mode, ROP2, fill, stretch, align
    case 0x0201: case 0x0209: case 0x001e: case 0x0127: case 0x0626: // colours, save, restore, escape
    case 0x0103:                                                       // map mode
        return true;
    default: return false;
    }
}

std::optional<std::size_t> dib_bytes(std::span<const std::uint8_t> header, std::size_t at, std::size_t& info_size) {
    const auto size = get<Word>(header, at);
    const auto width = get<std::int32_t>(header, at + 4), height = get<std::int32_t>(header, at + 8);
    const auto depth = get<Half>(header, at + 14);
    const auto compression = get<Word>(header, at + 16);
    const auto used = get<Word>(header, at + 32);
    if (!size || *size < 40 || !width || !height || !depth || !compression || !used || *compression) return std::nullopt;
    if (*width <= 0 || *width > 8192 || *height == 0 || *height < -8192 || *height > 8192) return std::nullopt;
    const Word d = *depth;
    if (d != 1 && d != 4 && d != 8 && d != 24 && d != 32) return std::nullopt;
    const Word colors = d <= 8 ? (*used ? std::min<Word>(*used, 1u << d) : 1u << d) : 0;
    info_size = *size + colors * 4;
    const std::size_t stride = (std::size_t(*width) * d + 31) / 32 * 4;
    return stride * std::size_t(*height < 0 ? -*height : *height);
}

} // namespace

Bytes build_emf(const Picture& p) {
    Bytes out;
    // ENHMETAHEADER with the description after it.
    const std::size_t description_bytes = p.description.size() * 2;
    const Word header_size = Word((108 + description_bytes + 3) & ~std::size_t(3));
    put<Word>(out, 0, emr_header);
    put<Word>(out, 4, header_size);
    put<std::int32_t>(out, 8, p.bounds.left);
    put<std::int32_t>(out, 12, p.bounds.top);
    put<std::int32_t>(out, 16, p.bounds.right);
    put<std::int32_t>(out, 20, p.bounds.bottom);
    put<std::int32_t>(out, 24, p.frame.left);
    put<std::int32_t>(out, 28, p.frame.top);
    put<std::int32_t>(out, 32, p.frame.right);
    put<std::int32_t>(out, 36, p.frame.bottom);
    put<Word>(out, 40, emf_signature);
    put<Word>(out, 44, 0x10000);
    put<Half>(out, 56, 1); // the handle table holds only the metafile itself
    put<Word>(out, 60, Word(p.description.size()));
    put<Word>(out, 64, p.description.empty() ? 0 : 108);
    put<std::int32_t>(out, 72, p.device_width);
    put<std::int32_t>(out, 76, p.device_height);
    put<std::int32_t>(out, 80, int(p.device_width * 25.4 / 96 + .5));
    put<std::int32_t>(out, 84, int(p.device_height * 25.4 / 96 + .5));
    put<std::int32_t>(out, 100, int(p.device_width * 25400.0 / 96 + .5));
    put<std::int32_t>(out, 104, int(p.device_height * 25400.0 / 96 + .5));
    for (std::size_t i = 0; i < p.description.size(); ++i) put<char16_t>(out, 108 + 2 * i, p.description[i]);
    out.resize(header_size);
    Word records = 1;
    for (const auto& b : p.blits) {
        const std::size_t start = out.size();
        const Word info_size = Word(b.info.size()), bits_size = Word(b.bits.size());
        const Word size = 80 + ((info_size + bits_size + 3) & ~3u);
        put<Word>(out, start, emr_stretchdibits);
        put<Word>(out, start + 4, size);
        put<std::int32_t>(out, start + 8, b.x);
        put<std::int32_t>(out, start + 12, b.y);
        put<std::int32_t>(out, start + 16, b.x + b.width - 1);
        put<std::int32_t>(out, start + 20, b.y + b.height - 1);
        put<std::int32_t>(out, start + 24, b.x);
        put<std::int32_t>(out, start + 28, b.y);
        put<std::int32_t>(out, start + 32, b.source_x);
        put<std::int32_t>(out, start + 36, b.source_y);
        put<std::int32_t>(out, start + 40, b.source_width);
        put<std::int32_t>(out, start + 44, b.source_height);
        put<Word>(out, start + 48, 80);
        put<Word>(out, start + 52, info_size);
        put<Word>(out, start + 56, 80 + info_size);
        put<Word>(out, start + 60, bits_size);
        put<Word>(out, start + 64, b.usage);
        put<Word>(out, start + 68, b.rop);
        put<std::int32_t>(out, start + 72, b.width);
        put<std::int32_t>(out, start + 76, b.height);
        out.insert(out.end(), b.info.begin(), b.info.end());
        out.insert(out.end(), b.bits.begin(), b.bits.end());
        out.resize(start + size);
        ++records;
    }
    const std::size_t eof = out.size();
    put<Word>(out, eof, emr_eof);
    put<Word>(out, eof + 4, 20);
    put<Word>(out, eof + 8, 0);
    put<Word>(out, eof + 12, 16);
    put<Word>(out, eof + 16, 20);
    ++records;
    put<Word>(out, 48, Word(out.size()));
    put<Word>(out, 52, records);
    return out;
}

Bytes build_wmf(const std::vector<Blit>& blits, int origin_x, int origin_y, int extent_x, int extent_y) {
    Bytes out(18, 0);
    Word largest = 5;
    auto record = [&](Half function, std::initializer_list<Half> words, const Bytes* tail = nullptr) {
        const std::size_t tail_words = tail ? (tail->size() + 1) / 2 : 0;
        const Word size = Word(3 + words.size() + tail_words);
        append<Word>(out, size);
        append<Half>(out, function);
        for (auto w : words) append<Half>(out, w);
        if (tail) {
            out.insert(out.end(), tail->begin(), tail->end());
            if (tail->size() % 2) out.push_back(0);
        }
        largest = std::max(largest, size);
    };
    record(0x020b, {Half(origin_y), Half(origin_x)}); // META_SETWINDOWORG: y, x
    record(0x020c, {Half(extent_y), Half(extent_x)}); // META_SETWINDOWEXT: y, x
    for (const auto& b : blits) {
        Bytes dib = b.info;
        dib.insert(dib.end(), b.bits.begin(), b.bits.end());
        // META_STRETCHDIB: rop, usage, source h, w, y, x, destination h, w, y, x, DIB
        record(0x0f43, {Half(b.rop & 0xffff), Half(b.rop >> 16), Half(b.usage), Half(b.source_height),
                        Half(b.source_width), Half(b.source_y), Half(b.source_x), Half(b.height), Half(b.width),
                        Half(b.y), Half(b.x)}, &dib);
    }
    record(0, {});
    put<Half>(out, 0, 1);      // memory metafile
    put<Half>(out, 2, 9);      // header words
    put<Half>(out, 4, 0x300);  // version
    put<Word>(out, 6, Word(out.size() / 2));
    put<Half>(out, 10, 0);     // objects
    put<Word>(out, 12, largest);
    put<Half>(out, 16, 0);
    return out;
}

bool valid_emf(std::span<const std::uint8_t> bytes) {
    const auto type = get<Word>(bytes, 0), size = get<Word>(bytes, 4), signature = get<Word>(bytes, 40);
    const auto total = get<Word>(bytes, 48);
    if (!type || *type != emr_header || !size || *size < 88 || !signature || *signature != emf_signature || !total ||
        *total != bytes.size()) return false;
    // Walk the record chain to EMR_EOF.
    std::size_t at = 0;
    while (at + 8 <= bytes.size()) {
        const auto record_type = *get<Word>(bytes, at), record_size = *get<Word>(bytes, at + 4);
        if (record_size < 8 || record_size % 4 || at + record_size > bytes.size()) return false;
        if (record_type == emr_eof) return at + record_size == bytes.size();
        at += record_size;
    }
    return false;
}

bool valid_wmf(std::span<const std::uint8_t> bytes) {
    const auto type = get<Half>(bytes, 0), header = get<Half>(bytes, 2);
    const auto size = get<Word>(bytes, 6);
    if (!type || (*type != 1 && *type != 2) || !header || *header != 9 || !size || std::size_t(*size) * 2 > bytes.size())
        return false;
    std::size_t at = 18;
    while (at + 6 <= bytes.size()) {
        const auto words = *get<Word>(bytes, at);
        const auto function = *get<Half>(bytes, at + 4);
        if (words < 3 || at + std::size_t(words) * 2 > bytes.size()) return false;
        if (!function) return true;
        at += std::size_t(words) * 2;
    }
    return false;
}

bool emf_record(std::span<const std::uint8_t> record, std::optional<Blit>& blit) {
    blit.reset();
    const auto type = get<Word>(record, 0);
    if (!type) return false;
    if (*type == emr_header || *type == emr_eof || emf_state(*type)) return true;
    if (*type != emr_stretchdibits) return false;
    Blit b;
    b.x = *get<std::int32_t>(record, 24);
    b.y = *get<std::int32_t>(record, 28);
    b.source_x = *get<std::int32_t>(record, 32);
    b.source_y = *get<std::int32_t>(record, 36);
    b.source_width = *get<std::int32_t>(record, 40);
    b.source_height = *get<std::int32_t>(record, 44);
    const Word info_at = *get<Word>(record, 48), info_size = *get<Word>(record, 52);
    const Word bits_at = *get<Word>(record, 56), bits_size = *get<Word>(record, 60);
    b.usage = *get<Word>(record, 64);
    b.rop = *get<Word>(record, 68);
    b.width = *get<std::int32_t>(record, 72);
    b.height = *get<std::int32_t>(record, 76);
    if (!info_size) return true; // a transfer without a bitmap applies only the ROP; nothing to show
    if (std::size_t(info_at) + info_size > record.size() || std::size_t(bits_at) + bits_size > record.size()) return false;
    std::size_t needed_info = 0;
    const auto needed_bits = dib_bytes(record, info_at, needed_info);
    if (!needed_bits || needed_info > info_size || *needed_bits > bits_size || b.usage) return false;
    b.info.assign(record.begin() + info_at, record.begin() + info_at + info_size);
    b.bits.assign(record.begin() + bits_at, record.begin() + bits_at + bits_size);
    blit = std::move(b);
    return true;
}

std::optional<EmfPlay> emf_blits(std::span<const std::uint8_t> bytes) {
    if (!valid_emf(bytes)) return std::nullopt;
    EmfPlay play;
    play.frame = {*get<std::int32_t>(bytes, 24), *get<std::int32_t>(bytes, 28), *get<std::int32_t>(bytes, 32),
                  *get<std::int32_t>(bytes, 36)};
    const auto dx = get<std::int32_t>(bytes, 72), dy = get<std::int32_t>(bytes, 76);
    const auto mx = get<std::int32_t>(bytes, 80), my = get<std::int32_t>(bytes, 84);
    if (dx && dy && mx && my && *mx > 0 && *my > 0) {
        play.pixels_per_mm_x = double(*dx) / *mx;
        play.pixels_per_mm_y = double(*dy) / *my;
    }
    std::size_t at = 0;
    while (at < bytes.size()) {
        const auto size = *get<Word>(bytes, at + 4);
        std::optional<Blit> blit;
        if (!emf_record(bytes.subspan(at, size), blit)) return std::nullopt;
        if (blit) play.blits.push_back(std::move(*blit));
        at += size;
    }
    return play;
}

std::optional<WmfPlay> wmf_blits(std::span<const std::uint8_t> bytes) {
    if (!valid_wmf(bytes)) return std::nullopt;
    WmfPlay play;
    std::size_t at = 18;
    while (at + 6 <= bytes.size()) {
        const auto words = *get<Word>(bytes, at);
        const auto function = *get<Half>(bytes, at + 4);
        const auto record = bytes.subspan(at, std::size_t(words) * 2);
        auto half = [&](std::size_t index) { return std::int16_t(*get<Half>(record, 6 + 2 * index)); };
        if (!function) return play;
        if (function == 0x020b && words >= 5) { play.origin_y = half(0); play.origin_x = half(1); }
        else if (function == 0x020c && words >= 5) { play.extent_y = half(0); play.extent_x = half(1); play.has_extent = true; }
        else if (function == 0x0f43 || function == 0x0b41) {
            // META_STRETCHDIB has a usage word after the ROP; META_DIBSTRETCHBLT does not.
            const bool usage = function == 0x0f43;
            const std::size_t first = usage ? 3 : 2;
            if (words < 3 + first + 8 + 20) return std::nullopt;
            Blit b;
            b.rop = Word(Half(half(0))) | (Word(Half(half(1))) << 16);
            b.usage = usage ? Word(Half(half(2))) : 0;
            b.source_height = half(first);
            b.source_width = half(first + 1);
            b.source_y = half(first + 2);
            b.source_x = half(first + 3);
            b.height = half(first + 4);
            b.width = half(first + 5);
            b.y = half(first + 6);
            b.x = half(first + 7);
            const std::size_t dib = 6 + 2 * (first + 8);
            std::size_t info_size = 0;
            const auto bits_size = dib_bytes(record, dib, info_size);
            if (!bits_size || b.usage || dib + info_size + *bits_size > record.size()) return std::nullopt;
            b.info.assign(record.begin() + dib, record.begin() + dib + info_size);
            b.bits.assign(record.begin() + dib + info_size, record.begin() + dib + info_size + *bits_size);
            play.blits.push_back(std::move(b));
        } else if (!wmf_state(function)) {
            return std::nullopt;
        }
        at += std::size_t(words) * 2;
    }
    return std::nullopt;
}

} // namespace transmute::win64::metafiles
