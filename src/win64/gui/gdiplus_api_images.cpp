#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_engine.hpp"

#include <algorithm>
#include <cstring>
#include <numbers>

// Bitmaps, their files and their properties, and image attributes.
//
// Public references:
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-image-flat
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-bitmap-flat
// https://learn.microsoft.com/windows/win32/gdiplus/-gdiplus-constant-image-encoder-parameter-constants
// https://learn.microsoft.com/windows/win32/api/gdipluseffects/
namespace transmute::win64::gdip {
namespace {

constexpr Guid by_page{0x7462dc86, 0x6180, 0x4c7e, {0x8e, 0x3f, 0xee, 0x73, 0x33, 0xa7, 0xa4, 0x83}},
               by_time{0x6aedbd6d, 0x3fb5, 0x418a, {0x83, 0xa6, 0x7f, 0x45, 0x22, 0x9d, 0xc8, 0x72}};

// ------------------------------------------------------------ making images

// Decodes what `read` returns. A failure to make sense of it is reported as
// `unreadable`, which differs between images and bitmaps.
template<class Read> Va load(Args& a, unsigned out, Status unreadable, const Read& read) {
    a.need({0, out});
    a.m.write<Va>(a.at(out), 0);
    try {
        return a.put_new(out, decode_image(read()));
    } catch (const Failure& f) {
        if (f.status == NotImplemented) throw;
        throw Failure{unreadable};
    }
}
template<Status unreadable> Va from_file(Args& a) { return load(a, 1, unreadable, [&] { return a.e.read_file(a.c, a.at(0)); }); }
Va from_stream(Args& a) { return load(a, 1, InvalidParameter, [&] { return a.e.read_stream(a.c, a.at(0)); }); }

Va from_scan0(Args& a) {
    const int w = a.i32(0), h = a.i32(1), stride = a.i32(2);
    const auto scan = a.at(4);
    a.need({5});
    if (scan && !stride) return InvalidParameter;
    a.m.write<Va>(a.at(5), 0);
    require(!scan || stride % 4 == 0);
    if (!scan) return a.put_new(5, std::make_shared<Image>(w, h, a.word(3)));
    check_size(w, h);
    require(known_format(a.word(3)));
    auto image = std::make_shared<Image>(1, 1, a.word(3));
    image->width = w;
    image->height = h;
    image->stride = stride;
    image->pixels.clear();
    image->external = scan;
    image->memory = &a.m;
    return a.put_new(5, image);
}

std::shared_ptr<Image> plain(std::shared_ptr<Image> image) {
    image->raw = raw_memory;
    return image;
}

Va from_dib(Args& a) {
    a.need({0, 1, 2});
    const auto header = a.list<Byte>(a.at(0), a.m.read<Word>(a.at(0)) == 12 ? 12 : 40);
    const auto info = a.list<Byte>(a.at(0), dib_info_size(header));
    std::size_t size;
    if (header.size() == 12) {
        Short v[4];
        std::memcpy(v, &header[4], 8);
        size = (std::size_t(v[0]) * v[3] + 31) / 32 * 4 * v[1];
    } else {
        DibHeader h;
        std::memcpy(&h, header.data(), sizeof h);
        const auto rows = std::abs(std::int64_t(h.height));
        check_size(h.width, rows);
        size = h.compression == 1 || h.compression == 2 ? h.length : (std::size_t(h.width) * h.depth + 31) / 32 * 4 * std::size_t(rows);
    }
    return a.put_new(2, plain(decode_dib(info, a.list<Byte>(a.at(1), size))));
}

// Copies a GDI bitmap in its own depth, with the colours it has.
std::shared_ptr<Image> of_hbitmap(Args& a, Va bitmap) {
    constexpr std::size_t info_size = 40 + 256 * 4;
    const Scratch info(a.e.vm, info_size);
    require(a.e.gdi(a.c, "GetObjectW", {bitmap, 32, info.at}) >= 24);
    a.m.write(info.at, DibHeader{40, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    const auto dc = a.e.gdi(a.c, "CreateCompatibleDC", {0});
    require(dc != 0, Win32Error);
    struct Done { Args& a; Va dc; ~Done() { a.e.gdi(a.c, "DeleteDC", {dc}); } } done{a, dc};
    require(a.e.gdi(a.c, "GetDIBits", {dc, bitmap, 0, 0, 0, info.at, 0}) != 0, Win32Error);
    auto header = a.m.read<DibHeader>(info.at);
    header.height = std::abs(header.height);
    check_size(header.width, header.height);
    if (header.compression != 3) header.compression = 0;
    header.used = 0;
    a.m.write(info.at, header);
    const auto size = (std::size_t(header.width) * header.depth + 31) / 32 * 4 * std::size_t(header.height);
    const Scratch bits(a.e.vm, size);
    require(a.e.gdi(a.c, "GetDIBits", {dc, bitmap, 0, Va(header.height), bits.at, info.at, 0}) != 0, Win32Error);
    a.m.write<Word>(info.at + offsetof(DibHeader, used), 0);
    const auto head = a.list<Byte>(info.at, info_size);
    return plain(decode_dib(std::span(head).first(dib_info_size(head)), a.list<Byte>(bits.at, size)));
}

Va from_hbitmap(Args& a) {
    a.need({0, 2});
    a.m.write<Va>(a.at(2), 0);
    return a.put_new(2, of_hbitmap(a, a.at(0)));
}

struct IconInfo { Word icon, x, y, pad; Va mask, color; };

Va from_hicon(Args& a) {
    a.need({0, 1});
    a.m.write<Va>(a.at(1), 0);
    const Scratch scratch(a.e.vm, sizeof(IconInfo));
    require(a.e.gdi(a.c, "GetIconInfo", {a.at(0), scratch.at}) != 0);
    const auto info = a.m.read<IconInfo>(scratch.at);
    struct Done {
        Args& a;
        IconInfo info;
        ~Done() { for (const auto bitmap : {info.mask, info.color}) if (bitmap) a.e.gdi(a.c, "DeleteObject", {bitmap}); }
    } done{a, info};
    require(info.icon && info.color && info.mask);
    const auto color = a.e.read_hbitmap(a.c, info.color), mask = a.e.read_hbitmap(a.c, info.mask);
    require(mask.width == color.width && mask.height == color.height);
    auto image = std::make_shared<Image>(color.width, color.height, format_32argb);
    // The mask alone decides what can be seen, as in Windows.
    std::vector<Word> row(std::size_t(color.width));
    for (int y = 0; y < color.height; ++y) {
        const auto start = std::size_t(y) * row.size();
        for (std::size_t x = 0; x < row.size(); ++x)
            row[x] = mask.pixels[start + x] & 0xffffff ? 0 : color.pixels[start + x] | 0xff000000u;
        image->write(0, y, row);
    }
    return a.put_new(1, image);
}

Va from_resource(Args& a) {
    a.need({1, 2});
    a.m.write<Va>(a.at(2), 0);
    const auto bitmap = a.e.gdi(a.c, "LoadImageW", {a.at(0), a.at(1), 0, 0, 0, 0x2000}); // LR_CREATEDIBSECTION
    require(bitmap != 0);
    struct Done { Args& a; Va bitmap; ~Done() { a.e.gdi(a.c, "DeleteObject", {bitmap}); } } done{a, bitmap};
    return a.put_new(2, of_hbitmap(a, bitmap));
}

// A 32-bit section, bottom row first. Bitmaps get premultiplied pixels over
// the background, icons straight ones.
Va section(Args& a, const Image& image, std::optional<Word> background) {
    const Scratch scratch(a.e.vm, 56);
    a.m.write(scratch.at, DibHeader{40, image.width, image.height, 1, 32, 0, 0, 0, 0, 0, 0});
    const auto bitmap = a.e.gdi(a.c, "CreateDIBSection", {0, scratch.at, 0, scratch.at + 48, 0, 0});
    require(bitmap != 0, OutOfMemory);
    const auto bits = a.m.read<Va>(scratch.at + 48);
    std::vector<Word> row(std::size_t(image.width));
    for (int y = 0; y < image.height; ++y) {
        image.read(0, y, row);
        if (background) for (auto& p : row) {
            const Word rest = 255 - (p >> 24);
            Word out = premultiply(p);
            for (unsigned shift = 0; shift < 24; shift += 8) out += ((*background >> shift & 255) * rest + 127) / 255 << shift;
            p = out;
        }
        a.m.write(bits + Va(image.height - 1 - y) * row.size() * 4, row.data(), row.size() * 4);
    }
    return bitmap;
}

Va to_hbitmap(Args& a) {
    a.need({1});
    const auto image = a.object<Image>(0);
    require(convertible(image->format));
    return a.put(1, section(a, *image, a.word(2)));
}

Va to_hicon(Args& a) {
    a.need({1});
    a.m.write<Va>(a.at(1), 0);
    const auto image = a.object<Image>(0);
    IconInfo info{1, 0, 0, 0, 0, section(a, *image, std::nullopt)};
    // GDI pads the rows of a bitmap's bits to 16 bits.
    const auto stride = (std::size_t(image->width) + 15) / 16 * 2;
    std::vector<Byte> mask(stride * std::size_t(image->height));
    std::vector<Word> row(std::size_t(image->width));
    for (int y = 0; y < image->height; ++y) {
        image->read(0, y, row);
        for (std::size_t x = 0; x < row.size(); ++x)
            if (!(row[x] >> 24)) mask[std::size_t(y) * stride + x / 8] |= Byte(0x80 >> x % 8);
    }
    const Scratch bits(a.e.vm, std::max(mask.size(), sizeof(IconInfo)));
    a.m.write(bits.at, mask.data(), mask.size());
    info.mask = a.e.gdi(a.c, "CreateBitmap", {Va(image->width), Va(image->height), 1, 1, bits.at});
    a.m.write(bits.at, info);
    const auto icon = info.mask ? a.e.gdi(a.c, "CreateIconIndirect", {bits.at}) : 0;
    for (const auto bitmap : {info.mask, info.color}) if (bitmap) a.e.gdi(a.c, "DeleteObject", {bitmap});
    require(icon != 0, Win32Error);
    return a.put(1, icon);
}

Va clone_image(Args& a) {
    a.need({1});
    const auto image = a.object<Image>(0);
    auto copy = image->clone();
    copy->frames = image->frames;
    copy->frame = image->frame;
    return a.put_new(1, copy);
}

template<bool whole> Va clone_area(Args& a) {
    a.need({6});
    const auto image = a.object<Image>(5);
    const auto r = a.rect(0, whole);
    const RectI area{int(std::lround(r.x)), int(std::lround(r.y)), int(std::lround(r.w)), int(std::lround(r.h))};
    require(known_format(a.word(4)) && area.w > 0 && area.h > 0 && area.x >= 0 && area.y >= 0 && area.w <= image->width - area.x &&
            area.h <= image->height - area.y);
    auto copy = image->copy(area, a.word(4));
    copy->raw = raw_memory;
    copy->properties.clear();
    return a.put_new(6, copy);
}

// ----------------------------------------------------------------- saving

constexpr Guid save_flag{0x292266fc, 0xac40, 0x47bf, {0x8c, 0xfc, 0xa8, 0x5b, 0x89, 0xa6, 0x55, 0xde}},
               quality_of{0x1d5be4b5, 0xfa4a, 0x452d, {0x9c, 0xdd, 0x5d, 0xb3, 0x51, 0x05, 0xe7, 0xeb}},
               depth_of{0x66087055, 0xad66, 0x4c7c, {0x9a, 0x18, 0x38, 0xa2, 0x31, 0x0b, 0x83, 0x37}},
               turn_of{0x8d0eb2d1, 0xa58e, 0x4ea8, {0xaa, 0x14, 0x10, 0x80, 0x74, 0xb7, 0xb6, 0xf9}},
               compression_of{0xe09d739d, 0xccd4, 0x44ee, {0x8e, 0xba, 0x3f, 0xbf, 0x8b, 0xe4, 0xfc, 0x58}},
               luminance_of{0xedb33bce, 0x0266, 0x4a77, {0xb9, 0x04, 0x27, 0x21, 0x60, 0x99, 0xe7, 0x17}},
               chrominance_of{0xf2e455dc, 0x09b3, 0x4316, {0x82, 0x60, 0x67, 0x6a, 0xda, 0x32, 0x48, 0x1c}};
enum : Word { MultiFrame = 18, LastFrame = 19, FlushFile = 20 };

struct Parameter { Guid id; Word count, type; Va value; };
static_assert(sizeof(Parameter) == 32);

// The parameters this encoder follows; the others only tune a file.
struct Options {
    Word save{}, turn{}, depth{};
    int quality{75};
    Options(Args& a, Va at) {
        if (!at) return;
        const auto count = a.m.read<Word>(at);
        require(count <= 64);
        for (const auto& p : a.list<Parameter>(at + 8, count)) {
            if (!p.count || !p.value) continue;
            const Word v = p.type == 1 || p.type == 7 ? a.m.read<Byte>(p.value) : p.type == 3 ? a.m.read<Short>(p.value) : a.m.read<Word>(p.value);
            if (p.id == save_flag) save = v;
            else if (p.id == quality_of) quality = int(std::min<Word>(v, 100));
            else if (p.id == depth_of) depth = v;
            else if (p.id == turn_of) turn = v;
        }
    }
};

std::shared_ptr<const Image> page_of(const Image& image, const Options& options, const Guid& id) {
    auto page = image.clone();
    if (id == codec(1) && options.turn >= 13 && options.turn <= 17) {
        constexpr int kinds[]{1, 2, 3, 4, 6};
        page->turn(kinds[options.turn - 13]);
    }
    if (id == codec(5) && options.depth) {
        const Word format = options.depth == 1 ? format_1bpp : options.depth == 4 ? format_4bpp : options.depth == 8 ? format_8bpp
                          : options.depth == 24 ? format_24rgb : options.depth == 32 ? format_32argb : page->format;
        if (format != page->format) page = page->copy({0, 0, page->width, page->height}, format);
    }
    return page;
}

void write(Args& a, const Image::Saving& to, int quality) {
    const auto data = encode_image(to.pages, to.codec, quality);
    if (to.stream) a.e.write_stream(a.c, to.stream, data);
    else a.e.write_file(a.c, to.file, data);
}

// Ends a file that was open for more pages.
void finish(Args& a, Image& image) {
    if (!image.saving) return;
    const auto to = std::move(*image.saving);
    image.saving.reset();
    struct Release {
        Args& a;
        Va stream;
        ~Release() {
            if (!stream) return;
            const std::array<Va, 1> args{stream};
            a.c.callback(a.m.read<Va>(a.m.read<Va>(stream) + 2 * sizeof(Va)), args);
        }
    } release{a, to.stream};
    if (to.stream || to.pages.size() > 1) write(a, to, 100);
}

template<bool stream> Va save_image(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({1, 2});
    const auto id = a.m.read<Guid>(a.at(2));
    require(std::ranges::any_of(codecs(), [&](const Codec& c) { return c.encodes && c.id == id; }), UnknownImageFormat);
    const Options options(a, a.at(3));
    finish(a, *image);
    Image::Saving to{id, stream ? std::u16string() : a.c.wide(a.at(1), 32768), stream ? a.at(1) : 0, {page_of(*image, options, id)}};
    const bool more = options.save == MultiFrame && id == codec(5);
    if (!more || !stream) write(a, to, options.quality);
    if (more) {
        if (stream) {
            const std::array<Va, 1> args{to.stream};
            a.c.callback(a.m.read<Va>(a.m.read<Va>(to.stream) + sizeof(Va)), args); // AddRef
        }
        image->saving = std::move(to);
    }
    return Ok;
}

Va add_page(Args& a, const Image& page, Va parameters) {
    const auto image = a.object<Image>(0);
    require(parameters != 0);
    const Options options(a, parameters);
    require(image->saving.has_value(), Win32Error);
    if (options.save == FlushFile) { finish(a, *image); return Ok; }
    require(options.save != MultiFrame, Win32Error);
    image->saving->pages.push_back(page_of(page, options, image->saving->codec));
    if (options.save == LastFrame) finish(a, *image);
    return Ok;
}
Va save_add(Args& a) { return add_page(a, *a.object<Image>(0), a.at(1)); }
Va save_add_image(Args& a) { return add_page(a, *a.object<Image>(1), a.at(2)); }

// What an encoder can be told: the parameters with their allowed values.
struct Choice { Guid id; Word type; std::vector<Word> values; Word count; };
std::vector<Choice> choices(Args& a) {
    a.need({1});
    const auto id = a.m.read<Guid>(a.at(1));
    if (id == codec(1))
        return {{turn_of, 4, {13, 14, 15, 16, 17}, 5}, {quality_of, 6, {0, 100}, 1}, {luminance_of, 3, {}, 0}, {chrominance_of, 3, {}, 0}};
    if (id == codec(5)) return {{compression_of, 4, {2, 3, 4, 5, 6}, 5}, {depth_of, 4, {1, 4, 8, 24, 32}, 5}, {save_flag, 4, {18}, 1}};
    const bool known = std::ranges::any_of(codecs(), [&](const Codec& c) { return c.encodes && c.id == id; });
    throw Failure{known ? NotImplemented : FileNotFound};
}
Word size_of(const std::vector<Choice>& list) {
    std::size_t n = 8 + list.size() * sizeof(Parameter);
    for (const auto& c : list) n += c.values.size() * 4;
    return Word(n);
}
Va parameter_list_size(Args& a) {
    a.object<Image>(0);
    a.need({2});
    return a.put(2, size_of(choices(a)));
}
Va parameter_list(Args& a) {
    a.object<Image>(0);
    a.need({3});
    const auto list = choices(a);
    require(a.word(2) == size_of(list));
    auto at = a.at(3) + 8, values = at + list.size() * sizeof(Parameter);
    a.m.write<Va>(a.at(3), list.size());
    for (const auto& c : list) {
        a.m.write(at, Parameter{c.id, c.count, c.type, c.values.empty() ? 0 : values});
        a.put_list(values, std::span<const Word>(c.values));
        at += sizeof(Parameter);
        values += c.values.size() * 4;
    }
    return Ok;
}

// ----------------------------------------------------------------- codecs

struct CodecInfo {
    Guid id, format;
    Va name, dll, kind, extensions, mime;
    Word flags, version, signatures, length;
    Va pattern, mask;
};
static_assert(sizeof(CodecInfo) == 104);

std::vector<const Codec*> codec_list(bool encoders) {
    std::vector<const Codec*> list;
    for (const auto& c : codecs()) if (c.encodes || !encoders) list.push_back(&c);
    return list;
}
Word size_of(const std::vector<const Codec*>& list) {
    std::size_t n = 0;
    for (const auto* c : list) {
        n += sizeof(CodecInfo) + c->pattern.size() * 2;
        for (const std::u16string_view text : {c->name, c->kind, c->extensions, c->mime}) n += (text.size() + 1) * 2;
    }
    return Word(n);
}
template<bool encoders> Va codecs_size(Args& a) {
    a.need({0, 1});
    const auto list = codec_list(encoders);
    a.put(0, Word(list.size()));
    return a.put(1, size_of(list));
}
template<bool encoders> Va codecs_fill(Args& a) {
    const auto list = codec_list(encoders);
    require(a.at(2) && a.word(0) == list.size() && a.word(1) == size_of(list), GenericError);
    auto at = a.at(2), text = at + list.size() * sizeof(CodecInfo);
    const auto put = [&](const char16_t* s) {
        const auto start = text;
        const auto n = (std::u16string_view(s).size() + 1) * 2;
        a.m.write(text, s, n);
        text += n;
        return start;
    };
    const auto put_bytes = [&](const std::vector<Byte>& v) {
        const auto start = text;
        a.put_list(text, std::span<const Byte>(v));
        text += v.size();
        return start;
    };
    for (const auto* c : list) {
        CodecInfo info{c->id, c->raw, put(c->name), 0, put(c->kind), put(c->extensions), put(c->mime),
                       0x10006u | (c->encodes ? 1u : 0u), 1, c->signatures, c->length, 0, 0};
        a.m.write(at, info);
        at += sizeof info;
    }
    at = a.at(2);
    for (const auto* c : list) { // after the texts, which need even addresses
        a.m.write(at + offsetof(CodecInfo, pattern), put_bytes(c->pattern));
        a.m.write(at + offsetof(CodecInfo, mask), put_bytes(c->mask));
        at += sizeof(CodecInfo);
    }
    return Ok;
}

// ----------------------------------------------------------------- pixels

struct BitmapData { Word width, height; int stride; Word format; Va scan, reserved; };
static_assert(sizeof(BitmapData) == 32);
enum : Word { ReadBits = 1, WriteBits = 2, CallerBits = 4 };

std::shared_ptr<void> guest_block(Args& a, std::size_t size, Va& at) {
    at = a.e.vm.allocate(std::max<std::size_t>(size, 16));
    require(at != 0, OutOfMemory);
    return {reinterpret_cast<void*>(at), [&vm = a.e.vm, block = at](void*) { vm.release(block); }};
}

void share_pixels(Args& a, Image& image) {
    if (image.external) return;
    Va at;
    auto hold = guest_block(a, image.pixels.size(), at);
    a.m.write(at, image.pixels.data(), image.pixels.size());
    image.hold = std::move(hold);
    image.external = at;
    image.memory = &a.m;
    std::vector<Byte>().swap(image.pixels);
}

Va lock_bits(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({4});
    require(!image->lock.active, WrongState);
    const RectI area = a.at(1) ? a.m.read<RectI>(a.at(1)) : RectI{0, 0, image->width, image->height};
    const Word mode = a.word(2), format = a.word(3);
    require(area.x >= 0 && area.y >= 0 && area.w > 0 && area.h > 0 && area.w <= image->width - area.x && area.h <= image->height - area.y);
    const bool same = format == image->format;
    require(same || (convertible(format) && convertible(image->format)));
    const auto depth = std::size_t(bits(format));
    const auto row = row_bytes(area.w, format);
    Image::Lock lock{0, area, format, mode, 0, false, false, true};
    if (mode & CallerBits) {
        const auto given = a.m.read<BitmapData>(a.at(4));
        require(given.scan != 0);
        lock.scan = given.scan;
        lock.stride = given.stride;
    } else if (same && std::size_t(area.x) * depth % 8 == 0) {
        share_pixels(a, *image);
        lock.direct = true;
        lock.stride = image->stride;
        lock.scan = image->external + Va(std::int64_t(area.y) * image->stride) + std::size_t(area.x) * depth / 8;
    } else {
        lock.stride = std::ptrdiff_t(stride_of(area.w, format));
        const auto size = std::size_t(lock.stride) * std::size_t(area.h);
        lock.scan = a.e.vm.allocate(std::max<std::size_t>(size, 16));
        require(lock.scan != 0, OutOfMemory);
        lock.owned = true;
    }
    if (!lock.direct && (mode & ReadBits || !(mode & CallerBits))) {
        std::vector<Word> colors(std::size_t(area.w));
        std::vector<Byte> line(lock.owned ? std::size_t(lock.stride) : row);
        const bool bytes = same && std::size_t(area.x) * depth % 8 == 0;
        for (int y = 0; y < area.h; ++y) {
            if (!(mode & ReadBits)) std::ranges::fill(line, Byte(0));
            else if (bytes) image->read_row(area.y + y, line.data(), std::size_t(area.x) * depth / 8, row);
            else {
                image->read(area.x, area.y + y, colors);
                write_pixels(line.data(), format, image->palette, 0, colors);
            }
            a.m.write(lock.scan + Va(std::int64_t(y) * lock.stride), line.data(), line.size());
        }
    }
    image->lock = lock;
    return a.put(4, BitmapData{Word(area.w), Word(area.h), int(lock.stride), format, lock.scan, 0});
}

Va unlock_bits(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({1});
    require(image->lock.active, WrongState);
    const auto lock = std::exchange(image->lock, {});
    struct Done { Args& a; const Image::Lock& lock; ~Done() { if (lock.owned) a.e.vm.release(lock.scan); } } done{a, lock};
    if (lock.direct || !(lock.mode & WriteBits)) return Ok;
    const auto row = row_bytes(lock.area.w, lock.format);
    const auto from = std::size_t(lock.area.x) * std::size_t(bits(lock.format));
    std::vector<Byte> line(row);
    std::vector<Word> colors(std::size_t(lock.area.w));
    for (int y = 0; y < lock.area.h; ++y) {
        a.m.read(lock.scan + Va(std::int64_t(y) * lock.stride), line.data(), row);
        if (lock.format == image->format && from % 8 == 0 && bits(lock.format) >= 8) image->write_row(lock.area.y + y, line.data(), from / 8, row);
        else {
            read_pixels(line.data(), lock.format, image->palette, 0, colors);
            image->write(lock.area.x, lock.area.y + y, colors);
        }
    }
    return Ok;
}

std::shared_ptr<Image> pixel(Args& a) {
    const auto image = a.object<Image>(0);
    require(a.i32(1) >= 0 && a.i32(2) >= 0 && a.i32(1) < image->width && a.i32(2) < image->height && convertible(image->format));
    require(!image->lock.active, WrongState);
    return image;
}
Va get_pixel(Args& a) {
    a.need({3});
    Word color;
    pixel(a)->read(a.i32(1), a.i32(2), {&color, 1});
    return a.put(3, color);
}
Va set_pixel(Args& a) {
    const Word color = a.word(3);
    pixel(a)->write(a.i32(1), a.i32(2), {&color, 1});
    return Ok;
}

Va set_resolution(Args& a) {
    const auto image = a.object<Image>(0);
    require(a.real(1) > 0 && a.real(2) > 0);
    image->dpi_x = a.real(1);
    image->dpi_y = a.real(2);
    return Ok;
}

Va get_palette(Args& a) {
    const auto& palette = a.object<Image>(0)->palette;
    a.need({1});
    require(a.i32(2) >= int(8 + palette.entries.size() * 4));
    a.put(1, std::array<Word, 2>{palette.flags, Word(palette.entries.size())});
    a.put_list(a.at(1) + 8, std::span<const Word>(palette.entries));
    return Ok;
}
Va set_palette(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({1});
    const auto head = a.m.read<std::array<Word, 2>>(a.at(1));
    require(head[1] > 0 && head[1] <= 256);
    image->palette = {head[0], a.list<Word>(a.at(1) + 8, head[1])};
    return Ok;
}

// The fixed palettes: a cube of levels for each channel, and the sixteen
// system colours that it does not have.
Palette fixed_palette(Word type) {
    static constexpr struct { int r, g, b; bool system; } cubes[]{
        {2, 2, 2, true}, {3, 3, 3, true}, {4, 4, 4, true}, {5, 5, 5, true}, {6, 6, 6, true}, {6, 7, 6, false}, {8, 8, 4, false}};
    if (type == 2) return {0x200, {0xff000000u, 0xffffffffu}};
    const auto& cube = cubes[type - 3];
    Palette out{type << 8, {}};
    const auto level = [](int i, int n) { return Word((i * 255 + (n - 1) / 2) / (n - 1)); };
    for (int r = 0; r < cube.r; ++r)
        for (int g = 0; g < cube.g; ++g)
            for (int b = 0; b < cube.b; ++b)
                out.entries.push_back(0xff000000u | level(r, cube.r) << 16 | level(g, cube.g) << 8 | level(b, cube.b));
    if (cube.system)
        for (const Word color : {0xc0c0c0u, 0x808080u, 0x800000u, 0x008000u, 0x000080u, 0x808000u, 0x800080u, 0x008080u})
            if (std::ranges::find(out.entries, color | 0xff000000u) == out.entries.end()) out.entries.push_back(color | 0xff000000u);
    return out;
}

Va initialize_palette(Args& a) {
    a.need({0});
    const auto type = a.word(1);
    require(type <= 9);
    const auto capacity = a.m.read<std::array<Word, 2>>(a.at(0))[1];
    if (type == 0) return Ok;
    Palette palette;
    if (type == 1) {
        const auto image = a.object<Image>(4);
        const int wanted = a.i32(2);
        require(wanted >= 2 && wanted <= 256);
        require(Word(wanted) <= capacity, GenericError);
        palette = optimal_palette(*image, Word(wanted) - a.flag(3));
        palette.flags = 0;
        palette.entries.resize(std::size_t(wanted) - a.flag(3), 0xff000000u);
        if (a.flag(3)) { palette.entries.push_back(0); palette.flags = 1; }
    } else palette = fixed_palette(type);
    require(palette.entries.size() <= capacity, GenericError);
    a.put(0, std::array<Word, 2>{palette.flags, Word(palette.entries.size())});
    a.put_list(a.at(0) + 8, std::span<const Word>(palette.entries));
    return Ok;
}

// Spreads the error of each pixel over its neighbours (Floyd-Steinberg).
void diffuse(Image& to, const Image& from) {
    const auto w = std::size_t(from.width);
    std::vector<Word> row(w), chosen(w);
    std::vector<std::array<float, 3>> now(w + 2), next(w + 2);
    for (int y = 0; y < from.height; ++y) {
        from.read(0, y, row);
        for (std::size_t x = 0; x < w; ++x) {
            Word wanted = row[x] & 0xff000000u;
            std::array<float, 3> want{};
            for (unsigned k = 0; k < 3; ++k) {
                want[k] = std::clamp(float(row[x] >> 8 * k & 255) + now[x + 1][k], 0.f, 255.f);
                wanted |= Word(std::lround(want[k])) << 8 * k;
            }
            chosen[x] = indexed(to.format) ? to.palette.entries[nearest(to.palette, wanted)] : wanted;
            if (!indexed(to.format)) { // what the narrower format keeps
                std::array<Byte, 8> cell{};
                write_pixels(cell.data(), to.format, to.palette, 0, {&wanted, 1});
                read_pixels(cell.data(), to.format, to.palette, 0, {&chosen[x], 1});
            }
            for (unsigned k = 0; k < 3; ++k) {
                const float error = want[k] - float(chosen[x] >> 8 * k & 255);
                now[x + 2][k] += error * 7 / 16;
                next[x][k] += error * 3 / 16;
                next[x + 1][k] += error * 5 / 16;
                next[x + 2][k] += error / 16;
            }
        }
        to.write(0, y, chosen);
        now.swap(next);
        std::ranges::fill(next, std::array<float, 3>{});
    }
}

Va convert_format(Args& a) {
    const auto image = a.object<Image>(0);
    const auto format = a.word(1), dither = a.word(2), type = a.word(3);
    require(known_format(format) && convertible(format) && convertible(image->format) && dither <= 10 && type <= 9);
    require(!image->lock.active, WrongState);
    auto out = std::make_shared<Image>(image->width, image->height, format);
    if (indexed(format)) {
        if (a.at(4)) {
            const auto head = a.m.read<std::array<Word, 2>>(a.at(4));
            require(head[1] > 0 && head[1] <= 1u << bits(format));
            out->palette = {head[0], a.list<Word>(a.at(4) + 8, head[1])};
        } else if (type == 1) out->palette = optimal_palette(*image, 1u << bits(format));
        else if (type) out->palette = fixed_palette(type);
        require(out->palette.entries.size() <= 1u << bits(format));
    }
    if (dither > 1 && bits(format) <= 16) diffuse(*out, *image);
    else {
        std::vector<Word> row(std::size_t(image->width));
        for (int y = 0; y < image->height; ++y) {
            image->read(0, y, row);
            out->write(0, y, row);
        }
    }
    image->format = format;
    image->stride = out->stride;
    image->pixels = std::move(out->pixels);
    image->external = 0;
    image->hold.reset();
    image->palette = std::move(out->palette);
    image->flags = out->flags;
    return Ok;
}

constexpr Word channels_of(Word format) { return format <= 1 ? 4 : format == 2 ? 3 : 1; }
Va histogram(Args& a) {
    const auto image = a.object<Image>(0);
    const auto format = a.word(1), count = channels_of(format);
    require(format <= 7 && a.word(2) == 256 && convertible(image->format));
    for (unsigned i = 0; i < 4; ++i) require((a.at(3 + i) != 0) == (i < count));
    std::vector<std::array<Word, 256>> tables(count);
    std::vector<Word> row(std::size_t(image->width));
    for (int y = 0; y < image->height; ++y) {
        image->read(0, y, row);
        for (Word p : row) {
            if (format == 1) p = premultiply(p);
            const Word v[4]{p >> 24, p >> 16 & 255, p >> 8 & 255, p & 255};
            if (format <= 2) for (std::size_t i = 0; i < count; ++i) ++tables[i][v[format == 2 ? i + 1 : i]];
            else ++tables[0][format == 3 ? (v[1] * 299 + v[2] * 587 + v[3] * 114 + 500) / 1000 : v[7 - format]];
        }
    }
    for (unsigned i = 0; i < count; ++i) a.put(3 + i, tables[i]);
    return Ok;
}

Va thumbnail(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({3});
    require(convertible(image->format), OutOfMemory);
    const int w = a.i32(1) ? a.i32(1) : 120, h = a.i32(2) ? a.i32(2) : 120;
    auto out = std::make_shared<Image>(w, h, format_32pargb);
    Graphics g;
    g.image = out;
    g.now.interpolation = 7; // InterpolationModeHighQualityBicubic
    g.now.pixel_offset = 2;
    Attributes attributes;   // edges must not mix with what lies outside
    attributes.wrap = FlipXY;
    draw(a.e.gui, g, *image, CGAffineTransformMakeScale(double(w) / image->width, double(h) / image->height),
         {0, 0, float(image->width), float(image->height)}, &attributes);
    return a.put_new(3, out);
}

// ----------------------------------------------------------------- frames

bool timed(const Image& image) { return image.frames ? image.frames->timed : image.raw == raw_gif; }

Va dimensions(Args& a) {
    const auto image = a.object<Image>(0);
    require(a.word(2) == 1);
    return a.put(1, timed(*image) ? by_time : by_page);
}
// The number of frames along a dimension, which only files have more than one of.
std::size_t frames_along(Args& a, const Image& image) {
    if (!image.frames) return 1;
    if (a.at(1)) require(a.m.read<Guid>(a.at(1)) == (image.frames->timed ? by_time : by_page), Win32Error);
    return image.frames->count;
}
Va select_frame(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({1});
    require(!image->lock.active, WrongState);
    if (!image->frames) return Ok;
    require(a.word(2) < frames_along(a, *image), Win32Error);
    image->select(a.word(2));
    return Ok;
}

// ------------------------------------------------------------- properties

struct PropertyItem { Word id, length; Short type, pad[3]; Va value; };
static_assert(sizeof(PropertyItem) == 24);

const Property& property(Args& a, const Image& image) {
    const auto it = std::ranges::find(image.properties, a.word(1), &Property::id);
    require(it != image.properties.end(), PropertyNotFound);
    return *it;
}
Word size_of(const Image& image) {
    std::size_t n = 0;
    for (const auto& p : image.properties) n += sizeof(PropertyItem) + p.value.size();
    return Word(n);
}
Va property_ids(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({2});
    require(a.word(1) == image->properties.size());
    std::vector<Word> ids;
    for (const auto& p : image->properties) ids.push_back(p.id);
    a.put_list(a.at(2), std::span<const Word>(ids));
    return Ok;
}
Va property_size(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({2});
    return a.put(2, Word(sizeof(PropertyItem) + property(a, *image).value.size()));
}
Va property_item(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({3});
    const auto& p = property(a, *image);
    require(a.word(2) == sizeof(PropertyItem) + p.value.size());
    const auto value = a.at(3) + sizeof(PropertyItem);
    a.put_list(value, std::span<const Byte>(p.value));
    return a.put(3, PropertyItem{p.id, Word(p.value.size()), p.type, {}, p.value.empty() ? 0 : value});
}
Va all_properties_size(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({1, 2});
    a.put(2, Word(image->properties.size()));
    return a.put(1, size_of(*image));
}
Va all_properties(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({3});
    require(a.word(2) == image->properties.size() && a.word(1) == size_of(*image));
    require(!image->properties.empty(), GenericError);
    auto at = a.at(3), value = at + image->properties.size() * sizeof(PropertyItem);
    for (const auto& p : image->properties) {
        a.m.write(at, PropertyItem{p.id, Word(p.value.size()), p.type, {}, p.value.empty() ? 0 : value});
        a.put_list(value, std::span<const Byte>(p.value));
        at += sizeof(PropertyItem);
        value += p.value.size();
    }
    return Ok;
}
Va set_property(Args& a) {
    const auto image = a.object<Image>(0);
    a.need({1});
    const auto item = a.m.read<PropertyItem>(a.at(1));
    require(item.type >= 1 && item.type <= 10 && item.length <= 1u << 26 && (item.value || !item.length));
    Property p{item.id, item.type, item.length ? a.list<Byte>(item.value, item.length) : std::vector<Byte>()};
    const auto it = std::ranges::find(image->properties, item.id, &Property::id);
    if (it != image->properties.end()) *it = std::move(p);
    else image->properties.push_back(std::move(p));
    return Ok;
}
Va remove_property(Args& a) {
    const auto image = a.object<Image>(0);
    const auto& p = property(a, *image);
    image->properties.erase(image->properties.begin() + (&p - image->properties.data()));
    return Ok;
}

// ---------------------------------------------------------------- effects

enum Kind : std::size_t { Blur, Sharpen, MatrixEffect, Table, Light, Hue, Levels, Tint, Balance, RedEye, Curve };
constexpr struct { Guid id; std::size_t size; } effect_kinds[]{
    {{0x633c80a4, 0x1843, 0x482b, {0x9e, 0xf2, 0xbe, 0x28, 0x34, 0xc5, 0xfd, 0xd4}}, 8},
    {{0x63cbf3ee, 0xc526, 0x402c, {0x8f, 0x71, 0x62, 0xc5, 0x40, 0xbf, 0x51, 0x42}}, 8},
    {{0x718f2615, 0x7933, 0x40e3, {0xa5, 0x11, 0x5f, 0x68, 0xfe, 0x14, 0xdd, 0x74}}, 100},
    {{0xa7ce72a9, 0x0f7f, 0x40d7, {0xb3, 0xcc, 0xd0, 0xc0, 0x2d, 0x5c, 0x32, 0x12}}, 1024},
    {{0xd3a1dbe1, 0x8ec4, 0x4c17, {0x9f, 0x4c, 0xea, 0x97, 0xad, 0x1c, 0x34, 0x3d}}, 8},
    {{0x8b2dd6c3, 0xeb07, 0x4d87, {0xa5, 0xf0, 0x71, 0x08, 0xe2, 0x6a, 0x9c, 0x5f}}, 12},
    {{0x99c354ec, 0x2a31, 0x4f3a, {0x8c, 0x34, 0x17, 0xa8, 0x03, 0xb3, 0x3a, 0x25}}, 12},
    {{0x1077af00, 0x2848, 0x4441, {0x94, 0x89, 0x44, 0xad, 0x4c, 0x2d, 0x7a, 0x2c}}, 8},
    {{0x537e597d, 0x251e, 0x48da, {0x96, 0x64, 0x29, 0xca, 0x49, 0x6b, 0x70, 0xf8}}, 12},
    {{0x74d29d05, 0x69a4, 0x4266, {0x95, 0x49, 0x3c, 0xc5, 0x28, 0x36, 0xb6, 0x32}}, 16},
    {{0xdd6a0022, 0x58e4, 0x4a67, {0x9d, 0x9b, 0xd4, 0x8e, 0xb8, 0x81, 0xa5, 0x3d}}, 12},
};

Va create_effect(Args& a) {
    a.need({0, 1});
    const auto id = a.m.read<Guid>(a.at(0));
    for (std::size_t i = 0; i < std::size(effect_kinds); ++i) {
        if (!(effect_kinds[i].id == id)) continue;
        auto effect = std::make_shared<Effect>();
        effect->kind = i;
        effect->parameters.resize(effect_kinds[i].size);
        return a.put_new(1, effect);
    }
    a.m.write<Va>(a.at(1), 0);
    return Win32Error;
}
Va effect_parameters(Args& a) {
    const auto effect = a.object<Effect>(0);
    a.need({1, 2});
    require(a.m.read<Word>(a.at(1)) >= effect->parameters.size());
    a.put(1, Word(effect->parameters.size()));
    a.put_list(a.at(2), std::span<const Byte>(effect->parameters));
    return Ok;
}
Va set_effect_parameters(Args& a) {
    const auto effect = a.object<Effect>(0);
    a.need({1});
    require(a.word(2) == effect->parameters.size());
    effect->parameters = a.list<Byte>(a.at(1), effect->parameters.size());
    return Ok;
}

// A Gaussian that has faded out at the radius, over premultiplied colours.
void blur(std::vector<Word>& pixels, int w, int h, double radius) {
    const int reach = int(std::ceil(std::clamp(radius, 0., 255.)));
    if (!reach) return;
    std::vector<float> weights(std::size_t(reach) + 1);
    const double sigma = radius / 2.5;
    double sum = 0;
    for (int i = 0; i <= reach; ++i) {
        weights[std::size_t(i)] = float(std::exp(-i * i / (2 * sigma * sigma)));
        sum += (i ? 2 : 1) * weights[std::size_t(i)];
    }
    for (auto& v : weights) v = float(v / sum);
    for (auto& p : pixels) p = premultiply(p);
    std::vector<Word> line;
    const auto pass = [&](int count, int length, std::size_t across, std::size_t along) {
        line.resize(std::size_t(length));
        for (int n = 0; n < count; ++n) {
            Word* const first = pixels.data() + std::size_t(n) * across;
            for (int i = 0; i < length; ++i) line[std::size_t(i)] = first[std::size_t(i) * along];
            for (int i = 0; i < length; ++i) {
                std::array<float, 4> total{};
                for (int k = -reach; k <= reach; ++k) {
                    const Word p = line[std::size_t(std::clamp(i + k, 0, length - 1))];
                    for (unsigned c = 0; c < 4; ++c) total[c] += weights[std::size_t(std::abs(k))] * float(p >> 8 * c & 255);
                }
                Word out = 0;
                for (unsigned c = 0; c < 4; ++c) out |= Word(std::clamp(std::lround(total[c]), 0l, 255l)) << 8 * c;
                first[std::size_t(i) * along] = out;
            }
        }
    };
    pass(h, w, std::size_t(w), 1);
    pass(w, h, 1, std::size_t(w));
    for (auto& p : pixels) p = unpremultiply(p);
}

Va apply_effect(Args& a) {
    const auto image = a.object<Image>(0);
    const auto effect = a.object<Effect>(1);
    RectI area{0, 0, image->width, image->height};
    if (a.at(2)) {
        const auto r = a.m.read<Rect>(a.at(2)); // a RECT, with edges
        const int left = std::max(r.left, 0), top = std::max(r.top, 0);
        area = {left, top, std::min<int>(r.right, image->width) - left, std::min<int>(r.bottom, image->height) - top};
        require(area.w > 0 && area.h > 0);
    }
    require(!image->lock.active, WrongState);
    if (a.flag(3)) return NotImplemented; // the tables made on the way
    apply(*effect, *image, area);
    return Ok;
}

// ------------------------------------------------------------- the tables

template<auto member> Va get(Args& a) { return a.put(1, (*a.object<Image>(0)).*member); }

Va dispose(Args& a) {
    a.need({0});
    const auto it = a.e.objects.find(a.at(0));
    const auto image = it == a.e.objects.end() ? nullptr : std::dynamic_pointer_cast<Image>(it->second);
    if (!image) return ObjectBusy; // what Windows says of anything unknown
    finish(a, *image);
    if (image->lock.owned) a.e.vm.release(image->lock.scan);
    image->lock = {};
    a.e.objects.erase(a.at(0));
    return Ok;
}

constexpr Entry images[]{
    {"GdipLoadImageFromFile", from_file<OutOfMemory>}, {"GdipLoadImageFromFileICM", from_file<OutOfMemory>},
    {"GdipCreateBitmapFromFile", from_file<InvalidParameter>}, {"GdipCreateBitmapFromFileICM", from_file<InvalidParameter>},
    {"GdipLoadImageFromStream", from_stream}, {"GdipLoadImageFromStreamICM", from_stream},
    {"GdipCreateBitmapFromStream", from_stream}, {"GdipCreateBitmapFromStreamICM", from_stream},
    {"GdipCreateBitmapFromScan0", from_scan0}, {"GdipCreateBitmapFromGdiDib", from_dib}, {"GdipCreateBitmapFromHBITMAP", from_hbitmap},
    {"GdipCreateBitmapFromHICON", from_hicon}, {"GdipCreateBitmapFromResource", from_resource},
    {"GdipCreateHBITMAPFromBitmap", to_hbitmap}, {"GdipCreateHICONFromBitmap", to_hicon},
    {"GdipCloneImage", clone_image}, {"GdipCloneBitmapArea", clone_area<false>}, {"GdipCloneBitmapAreaI", clone_area<true>},
    {"GdipDisposeImage", dispose},
    {"GdipSaveImageToFile", save_image<false>}, {"GdipSaveImageToStream", save_image<true>},
    {"GdipSaveAdd", save_add}, {"GdipSaveAddImage", save_add_image},
    {"GdipGetEncoderParameterListSize", parameter_list_size}, {"GdipGetEncoderParameterList", parameter_list},
    {"GdipGetImageEncodersSize", codecs_size<true>}, {"GdipGetImageDecodersSize", codecs_size<false>},
    {"GdipGetImageEncoders", codecs_fill<true>}, {"GdipGetImageDecoders", codecs_fill<false>},
    {"GdipGetImageWidth", get<&Image::width>}, {"GdipGetImageHeight", get<&Image::height>},
    {"GdipGetImageDimension", [](Args& a) -> Va {
        const auto image = a.object<Image>(0);
        a.need({1, 2});
        a.put_real(1, image->width);
        return a.put_real(2, image->height);
    }},
    {"GdipGetImageBounds", [](Args& a) -> Va {
        const auto image = a.object<Image>(0);
        a.need({1, 2});
        a.put(1, RectF{0, 0, float(image->width), float(image->height)});
        return a.put<Word>(2, 2); // UnitPixel
    }},
    {"GdipGetImageFlags", get<&Image::flags>}, {"GdipGetImageRawFormat", get<&Image::raw>}, {"GdipGetImagePixelFormat", get<&Image::format>},
    {"GdipGetImageType", [](Args& a) -> Va { a.object<Image>(0); return a.put<Word>(1, 1); }},
    {"GdipGetImageHorizontalResolution", [](Args& a) -> Va { return a.put_real(1, a.object<Image>(0)->dpi_x); }},
    {"GdipGetImageVerticalResolution", [](Args& a) -> Va { return a.put_real(1, a.object<Image>(0)->dpi_y); }},
    {"GdipBitmapSetResolution", set_resolution},
    {"GdipBitmapGetPixel", get_pixel}, {"GdipBitmapSetPixel", set_pixel},
    {"GdipBitmapLockBits", lock_bits}, {"GdipBitmapUnlockBits", unlock_bits},
    {"GdipGetImagePaletteSize", [](Args& a) -> Va {
        return a.put(1, Word(8 + 4 * std::max<std::size_t>(1, a.object<Image>(0)->palette.entries.size())));
    }},
    {"GdipGetImagePalette", get_palette}, {"GdipSetImagePalette", set_palette},
    {"GdipInitializePalette", initialize_palette}, {"GdipBitmapConvertFormat", convert_format},
    {"GdipBitmapGetHistogramSize", [](Args& a) -> Va { return a.put<Word>(1, 256); }}, {"GdipBitmapGetHistogram", histogram},
    {"GdipImageRotateFlip", [](Args& a) -> Va {
        const auto image = a.object<Image>(0);
        require(a.word(1) <= 7);
        require(!image->lock.active, WrongState);
        image->turn(a.i32(1));
        return Ok;
    }},
    {"GdipGetImageThumbnail", thumbnail},
    {"GdipImageForceValidation", [](Args& a) -> Va { a.object<Image>(0); return Ok; }},
    {"GdipImageSetAbort", [](Args& a) -> Va { a.object<Image>(0); return Ok; }},
    {"GdipImageGetFrameDimensionsCount", [](Args& a) -> Va { a.object<Image>(0); return a.put<Word>(1, 1); }},
    {"GdipImageGetFrameDimensionsList", dimensions},
    {"GdipImageGetFrameCount", [](Args& a) -> Va {
        const auto image = a.object<Image>(0);
        a.need({2});
        return a.put(2, Word(frames_along(a, *image)));
    }},
    {"GdipImageSelectActiveFrame", select_frame},
    {"GdipGetPropertyCount", [](Args& a) -> Va { return a.put(1, Word(a.object<Image>(0)->properties.size())); }},
    {"GdipGetPropertyIdList", property_ids}, {"GdipGetPropertyItemSize", property_size}, {"GdipGetPropertyItem", property_item},
    {"GdipGetPropertySize", all_properties_size}, {"GdipGetAllPropertyItems", all_properties},
    {"GdipSetPropertyItem", set_property}, {"GdipRemovePropertyItem", remove_property},
    {"GdipCreateEffect", create_effect}, {"GdipDeleteEffect", [](Args& a) -> Va { a.object<Effect>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipGetEffectParameterSize", [](Args& a) -> Va { return a.put(1, Word(a.object<Effect>(0)->parameters.size())); }},
    {"GdipGetEffectParameters", effect_parameters}, {"GdipSetEffectParameters", set_effect_parameters},
    {"GdipBitmapApplyEffect", apply_effect},
};

// ------------------------------------------------------------- attributes

// One ColorAdjustType of the attributes, by the second argument.
Adjustment& kind_of(Args& a) {
    const auto attributes = a.object<Attributes>(0);
    require(a.word(1) < 5);
    return attributes->kinds[a.word(1)];
}

Va set_matrix(Args& a) {
    auto& kind = kind_of(a);
    if (!a.flag(2)) {
        kind.matrix.reset();
        kind.grays.reset();
        return Ok;
    }
    a.need({3});
    require(a.word(5) <= 2 && (a.word(5) != 2 || a.at(4)));
    using M = std::array<float, 25>;
    kind.matrix = a.m.read<M>(a.at(3));
    kind.grays = a.at(4) ? std::optional(a.m.read<M>(a.at(4))) : std::nullopt;
    kind.matrix_flags = a.i32(5);
    kind.set = true;
    return Ok;
}

Va set_remap(Args& a) {
    auto& kind = kind_of(a);
    if (!a.flag(2)) { kind.remap.clear(); return Ok; }
    a.need({4});
    require(a.i32(3) > 0);
    kind.remap.clear();
    for (const auto& pair : a.list<std::array<Word, 2>>(a.at(4), a.word(3))) kind.remap.emplace_back(pair[0], pair[1]);
    kind.set = true;
    return Ok;
}

template<std::optional<float> Adjustment::* member> Va set_number(Args& a) {
    auto& kind = kind_of(a);
    if (!a.flag(2)) { (kind.*member).reset(); return Ok; }
    if constexpr (member == &Adjustment::gamma) require(a.real(3) > 0);
    kind.*member = a.real(3);
    kind.set = true;
    return Ok;
}

Va adjusted_palette(Args& a) {
    const auto attributes = a.object<Attributes>(0);
    a.need({1});
    require(a.word(2) >= 1 && a.word(2) < 5);
    const auto count = a.m.read<std::array<Word, 2>>(a.at(1))[1];
    require(count > 0 && count <= 256);
    auto entries = a.list<Word>(a.at(1) + 8, count);
    const auto& kind = attributes->of(a.i32(2));
    if (kind.active()) for (auto& p : entries) p = kind(p);
    a.put_list(a.at(1) + 8, std::span<const Word>(entries));
    return Ok;
}

constexpr Entry attributes[]{
    {"GdipCreateImageAttributes", [](Args& a) -> Va { return a.put_new(0, std::make_shared<Attributes>()); }},
    {"GdipCloneImageAttributes", [](Args& a) -> Va { return a.put_new(1, std::make_shared<Attributes>(*a.object<Attributes>(0))); }},
    {"GdipDisposeImageAttributes", [](Args& a) -> Va { a.object<Attributes>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipResetImageAttributes", [](Args& a) -> Va { kind_of(a) = {}; return Ok; }},
    {"GdipSetImageAttributesToIdentity", [](Args& a) -> Va { auto& kind = kind_of(a); kind = {}; kind.set = true; return Ok; }},
    {"GdipSetImageAttributesColorMatrix", set_matrix}, {"GdipSetImageAttributesRemapTable", set_remap},
    {"GdipSetImageAttributesGamma", set_number<&Adjustment::gamma>}, {"GdipSetImageAttributesThreshold", set_number<&Adjustment::threshold>},
    {"GdipSetImageAttributesNoOp", [](Args& a) -> Va {
        auto& kind = kind_of(a);
        kind.noop = a.flag(2);
        kind.set |= kind.noop;
        return Ok;
    }},
    {"GdipSetImageAttributesColorKeys", [](Args& a) -> Va {
        auto& kind = kind_of(a);
        if (a.flag(2)) kind.key = {a.word(3), a.word(4)}, kind.set = true;
        else kind.key.reset();
        return Ok;
    }},
    {"GdipSetImageAttributesOutputChannel", [](Args& a) -> Va { kind_of(a); return a.flag(2) ? NotImplemented : Ok; }},
    {"GdipSetImageAttributesWrapMode", [](Args& a) -> Va {
        const auto attributes = a.object<Attributes>(0);
        require(a.word(1) <= 4);
        attributes->wrap = a.i32(1);
        attributes->outside = a.word(2);
        return Ok;
    }},
    {"GdipSetImageAttributesCachedBackground", [](Args& a) -> Va { a.object<Attributes>(0); return Ok; }},
    {"GdipGetImageAttributesAdjustedPalette", adjusted_palette},
};

} // namespace

void apply(const Effect& effect, Image& image, RectI area) {
    require(effect.kind == Blur || effect.kind == MatrixEffect || effect.kind == Table, NotImplemented);
    const auto w = std::size_t(area.w);
    std::vector<Word> pixels(w * std::size_t(area.h));
    for (int y = 0; y < area.h; ++y) image.read(area.x, area.y + y, {&pixels[std::size_t(y) * w], w});
    if (effect.kind == Blur) {
        float radius;
        std::memcpy(&radius, effect.parameters.data(), 4);
        require(radius >= 0 && radius <= 255);
        blur(pixels, area.w, area.h, radius);
    } else if (effect.kind == Table) { // for blue, green, red and alpha
        for (auto& p : pixels) {
            Word out = 0;
            for (unsigned c = 0; c < 4; ++c) out |= Word(effect.parameters[c * 256 + (p >> 8 * c & 255)]) << 8 * c;
            p = out;
        }
    } else {
        Adjustment adjust;
        adjust.matrix.emplace();
        std::memcpy(adjust.matrix->data(), effect.parameters.data(), 100);
        for (auto& p : pixels) p = adjust(p);
    }
    for (int y = 0; y < area.h; ++y) image.write(area.x, area.y + y, {&pixels[std::size_t(y) * w], w});
}

std::span<const Entry> image_calls() { return images; }
std::span<const Entry> attribute_calls() { return attributes; }

} // namespace transmute::win64::gdip
