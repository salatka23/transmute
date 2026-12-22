// OLEAUT32's standard picture and font objects: IPicture, IPictureDisp, IFont
// and IFontDisp as described on Microsoft Learn, the picture stream ("lt"
// header, size, file) and the font stream of [MS-OFORMS] 2.4.12. Pictures are
// BMP, GIF, JPEG, icon, cursor, placeable metafile and enhanced metafile
// files; Windows does not read PNG here either.
#include "win64/runtime/ole_objects.hpp"

#include "win64/runtime/com_wic.hpp"

#include <cmath>
#include <map>

namespace transmute::win64 {
namespace {

using namespace ole;
using service::Bytes;
using String = std::u16string;
constexpr std::string_view P = "ole.pictures", G = "gdi32.dll", U = "user32.dll", K = "kernel32.dll", A = "oleaut32.dll";
constexpr Dword bad_property = 0x800a017c, member_missing = 0x80020003, type_mismatch = 0x80020005, bad_name = 0x80020006,
                bad_interface = 0x80020001, bad_count = 0x8002000e, not_optional = 0x8002000f;
constexpr Guid iid_picture = guid(0x7bf80980,0xbf32,0x101a,0x8bbb00aa00300cab), iid_picture_disp = guid(0x7bf80981,0xbf32,0x101a,0x8bbb00aa00300cab),
               iid_font = guid(0xbef6e002,0xa874,0x101a,0x8bba00aa00300cab), iid_font_disp = guid(0xbef6e003,0xa874,0x101a,0x8bba00aa00300cab),
               iid_font_events = guid(0x4ef6100a,0xaf88,0x11d0,0x984600c04fc29993), iid_property_notify = guid(0x9bfbbc02,0xeff1,0x101a,0x84ed00aa00341d07),
               iid_property_bag = guid(0x37d84f60,0x42cb,0x11ce,0x813500aa004bb851),
               class_font = guid(0x0be35203,0x8f91,0x11ce,0x9de300aa004bb851), class_picture = guid(0x0be35204,0x8f91,0x11ce,0x9de300aa004bb851);

Va gdi32(Context& x, std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,G,name,args); }
Va user(Context& x, std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,U,name,args); }
Va automation(Context& x, std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,A,name,args); }

// A memory device context for one operation.
struct Canvas {
    Context& x;
    Va dc;
    explicit Canvas(Context& context) : x(context), dc(gdi32(x,"CreateCompatibleDC",{0})) {}
    ~Canvas() { gdi32(x,"DeleteDC",{dc}); }
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;
};
std::pair<int,int> resolution(Context& x) {
    Canvas canvas(x);
    return {int(gdi32(x,"GetDeviceCaps",{canvas.dc,88})),int(gdi32(x,"GetDeviceCaps",{canvas.dc,90}))};
}
// value*a/b, rounded to nearest away from zero as MulDiv does.
int scaled(std::int64_t value, std::int64_t a, std::int64_t b) {
    if (!b) return 0;
    const auto product = value*a;
    const auto half = std::abs(b)/2;
    return int((product >= 0 ? product+half : product-half)/b);
}

// Objects of one class, kept by the host while the guest block lives.
template <class T> struct Kept { std::map<Va,std::shared_ptr<T>> list; };
template <class T> std::shared_ptr<T> object_of(Context& x, const char* key, Va block) {
    return CoreOps::with_state<Kept<T>>(x,key,[&](Kept<T>& s) { return s.list.at(block); });
}
template <class T> void keep(Context& x, const char* key, Va block, std::shared_ptr<T> value) {
    CoreOps::with_state<Kept<T>>(x,key,[&](Kept<T>& s) {
        if (value) s.list[block] = std::move(value);
        else s.list.erase(block);
        return 0;
    });
}

// ---- Files -----------------------------------------------------------------

template <class T> T at(const Bytes& data, std::size_t offset) {
    T out{};
    if (offset+sizeof(T) <= data.size()) std::memcpy(&out,data.data()+offset,sizeof(T));
    return out;
}

struct Indexed {
    unsigned width{}, height{};
    std::vector<std::uint8_t> pixels;           // one palette index each, from the top
    std::vector<std::array<std::uint8_t,4>> colors; // blue, green, red, 0
    int transparent{-1};
};

// GIF87a and GIF89a, first image: https://www.w3.org/Graphics/GIF/spec-gif89a.txt
std::optional<Indexed> read_gif(const Bytes& data) {
    if (data.size() < 13 || (std::memcmp(data.data(),"GIF87a",6) && std::memcmp(data.data(),"GIF89a",6))) return std::nullopt;
    Indexed image;
    image.width = at<std::uint16_t>(data,6);
    image.height = at<std::uint16_t>(data,8);
    if (!image.width || !image.height || image.width > imaging::dimension_limit || image.height > imaging::dimension_limit) return std::nullopt;
    std::size_t pos = 13;
    const auto palette = [&](unsigned flags) {
        const auto count = std::size_t{2} << (flags & 7);
        if (pos+count*3 > data.size()) return false;
        image.colors.clear();
        for (std::size_t i = 0; i < count; ++i, pos += 3) image.colors.push_back({data[pos+2],data[pos+1],data[pos],0});
        return true;
    };
    if (data[10] & 0x80 && !palette(data[10])) return std::nullopt;
    const auto background = data[11];
    const auto skip = [&] {
        while (pos < data.size() && data[pos]) pos += 1+data[pos];
        ++pos;
    };
    while (pos < data.size()) {
        const auto kind = data[pos++];
        if (kind == 0x21) {
            if (pos+6 < data.size() && data[pos] == 0xf9 && data[pos+2] & 1) image.transparent = data[pos+5];
            ++pos;
            skip();
            continue;
        }
        if (kind != 0x2c || pos+9 >= data.size()) return std::nullopt;
        const unsigned left = at<std::uint16_t>(data,pos), top = at<std::uint16_t>(data,pos+2),
                       width = at<std::uint16_t>(data,pos+4), height = at<std::uint16_t>(data,pos+6), flags = data[pos+8];
        pos += 9;
        if (flags & 0x80 && !palette(flags)) return std::nullopt;
        if (image.colors.empty() || !width || pos >= data.size()) return std::nullopt;
        image.pixels.assign(std::size_t{image.width}*image.height,std::uint8_t(image.transparent >= 0 ? image.transparent : background));
        const unsigned minimum = data[pos++];
        if (minimum < 1 || minimum > 11) return std::nullopt;
        // LZW with codes of up to 12 bits, in blocks of up to 255 bytes.
        struct Code { std::uint16_t previous; std::uint8_t last, first; std::uint16_t length; };
        std::vector<Code> codes(4096);
        const unsigned clear = 1u << minimum, end = clear+1;
        for (unsigned i = 0; i < clear && i < 4096; ++i) codes[i] = {0,std::uint8_t(i),std::uint8_t(i),1};
        unsigned bits = minimum+1, next = clear+2, held = 0, left_in_block = 0;
        int previous = -1;
        std::uint32_t window = 0;
        std::size_t done = 0;
        const auto total = std::size_t{width}*height;
        std::vector<std::uint8_t> run;
        const auto put = [&](std::uint8_t color) {
            unsigned line = unsigned(done/width);
            const unsigned column = unsigned(done%width);
            ++done;
            if (flags & 0x40) { // interlaced: every 8th line, then those between
                unsigned rest = line, start = 0, step = 8;
                for (const auto& pass : {std::pair{0u,8u},{4u,8u},{2u,4u},{1u,2u}}) {
                    std::tie(start,step) = pass;
                    const auto lines = height > start ? (height-start+step-1)/step : 0;
                    if (rest < lines) break;
                    rest -= lines;
                }
                line = start+rest*step;
            }
            if (left+column < image.width && top+line < image.height)
                image.pixels[std::size_t{top+line}*image.width+left+column] = color;
        };
        while (done < total) {
            while (held < bits) {
                if (!left_in_block) {
                    if (pos >= data.size() || !data[pos]) break;
                    left_in_block = data[pos++];
                }
                if (pos >= data.size()) break;
                window |= std::uint32_t{data[pos++]} << held;
                held += 8;
                --left_in_block;
            }
            if (held < bits) break; // a cut file shows what there is
            const unsigned code = window & ((1u << bits)-1);
            window >>= bits;
            held -= bits;
            if (code == end) break;
            if (code == clear) { bits = minimum+1; next = clear+2; previous = -1; continue; }
            if (previous < 0 ? code >= clear : code > next || (code == next && next >= 4096)) break;
            const unsigned source = code < next ? code : unsigned(previous);
            run.clear();
            for (unsigned at = source, n = codes[source].length; n; --n, at = codes[at].previous) run.push_back(codes[at].last);
            std::ranges::reverse(run);
            if (code == next && previous >= 0) run.push_back(run.front());
            if (previous >= 0 && next < 4096) {
                codes[next] = {std::uint16_t(previous),run.front(),codes[previous].first,std::uint16_t(codes[previous].length+1)};
                if (++next == 1u << bits && bits < 12) ++bits;
            }
            previous = int(code);
            for (const auto color : run) if (done < total) put(color);
        }
        return image;
    }
    return std::nullopt;
}

struct Header { // BITMAPINFOHEADER
    Dword size{40};
    std::int32_t width{}, height{};
    std::uint16_t planes{1}, bits{};
    Dword compression{}, image{}, x{}, y{}, used{}, important{};
};

// A DIB section with these rows, given from the bottom and padded to 4 bytes.
Va section(Context& x, const Bytes& info, const std::uint8_t* rows, std::size_t size) {
    Local local(x);
    const auto out = local.room(8);
    const auto bitmap = gdi32(x,"CreateDIBSection",{0,local.bytes(info.data(),info.size()),0,out,0,0});
    if (bitmap && size) x.m.write(x.m.read<Va>(out),rows,size);
    return bitmap;
}

Va load_dib(Context& x, const Bytes& file) {
    const auto start = at<Dword>(file,10), size = at<Dword>(file,14);
    if (size == 12) { // BITMAPCOREHEADER: three-byte colours
        Header header;
        header.width = at<std::uint16_t>(file,18);
        header.height = at<std::uint16_t>(file,20);
        header.bits = at<std::uint16_t>(file,24);
        Bytes info(40);
        std::memcpy(info.data(),&header,40);
        if (header.bits <= 8)
            for (unsigned i = 0; i < 1u << header.bits; ++i)
                info.insert(info.end(),{at<std::uint8_t>(file,26+i*3),at<std::uint8_t>(file,27+i*3),at<std::uint8_t>(file,28+i*3),0});
        const auto rows = std::size_t((header.width*header.bits+31)/32*4)*header.height;
        return start+rows <= file.size() && rows ? section(x,info,file.data()+start,rows) : 0;
    }
    if (size < 40 || start < 14+size || start >= file.size()) return 0;
    auto header = at<Header>(file,14);
    const auto lines = std::abs(std::int64_t{header.height});
    if (header.width <= 0 || !lines || header.width > int(imaging::dimension_limit) || lines > imaging::dimension_limit) return 0;
    if (header.compression == 0 || header.compression == 3) {
        const auto rows = std::size_t((std::int64_t{header.width}*header.bits+31)/32*4*lines);
        if (start+rows > file.size()) return 0;
        return section(x,Bytes(file.begin()+14,file.begin()+start),file.data()+start,rows);
    }
    imaging::Surface surface;
    if (imaging::decode_bmp(file,surface) == imaging::Decode::Success && surface.layout == imaging::Layout::Bgr24) return ~Va{};
    // Run lengths: let GDI expand them into a section of the same depth.
    auto plain = Bytes(file.begin()+14,file.begin()+start);
    std::memset(plain.data()+16,0,8);
    const auto bitmap = section(x,plain,nullptr,0);
    if (!bitmap) return 0;
    Local local(x);
    Canvas canvas(x);
    const auto info = local.bytes(file.data()+14,start-14), data = local.bytes(file.data()+start,file.size()-start);
    if (gdi32(x,"SetDIBits",{canvas.dc,bitmap,0,Va(lines),data,info,0})) return bitmap;
    gdi32(x,"DeleteObject",{bitmap});
    return 0;
}

Va load_surface(Context& x, const imaging::Surface& surface) { // rows from the top, 24 bits
    if (surface.layout != imaging::Layout::Bgr24 && surface.layout != imaging::Layout::Gray8) return 0;
    Header header;
    header.width = int(surface.width);
    header.height = int(surface.height);
    header.bits = 24;
    Bytes info(40);
    std::memcpy(info.data(),&header,40);
    const std::size_t pitch = (std::size_t{surface.width}*3+3) & ~std::size_t{3};
    const auto from = surface.bytes.size()/surface.height;
    Bytes rows(pitch*surface.height);
    for (unsigned y = 0; y < surface.height; ++y) {
        const auto* source = surface.bytes.data()+from*y;
        auto* target = rows.data()+pitch*(surface.height-1-y);
        if (surface.layout == imaging::Layout::Bgr24) std::memcpy(target,source,std::size_t{surface.width}*3);
        else for (unsigned i = 0; i < surface.width; ++i) std::memset(target+i*3,source[i],3);
    }
    return section(x,info,rows.data(),rows.size());
}

// ---- Pictures --------------------------------------------------------------

enum : int { uninitialized = -1, none, bitmap, metafile, icon, enhanced };
struct Picture {
    int type{uninitialized};
    Va handle{}, palette{}, dc{};
    bool own{}, keep{}, dirty{};
    int width{}, height{};       // HIMETRIC
    int columns{}, rows{};       // pixels
    std::optional<Dword> transparent;
    Bytes file;                  // as loaded
};
constexpr const char* picture_key = "ole.pictures";
std::shared_ptr<Picture> picture(Context& x) { return object_of<Picture>(x,picture_key,self(x)); }

void forget(Context& x, Picture& it) {
    if (it.own && it.handle) {
        switch (it.type) {
        case bitmap: gdi32(x,"DeleteObject",{it.handle}); if (it.palette) gdi32(x,"DeleteObject",{it.palette}); break;
        case metafile: gdi32(x,"DeleteMetaFile",{it.handle}); break;
        case icon: user(x,"DestroyIcon",{it.handle}); break;
        case enhanced: gdi32(x,"DeleteEnhMetaFile",{it.handle}); break;
        }
    }
    it = {};
}

void measure(Context& x, Picture& it) {
    Local local(x);
    const auto info = local.room(104);
    const auto bitmap_size = [&](Va handle) -> std::pair<int,int> {
        if (!gdi32(x,"GetObjectW",{handle,32,info})) return {};
        return {x.m.read<std::int32_t>(info+4),std::abs(x.m.read<std::int32_t>(info+8))};
    };
    if (it.type == bitmap) std::tie(it.columns,it.rows) = bitmap_size(it.handle);
    else if (it.type == icon) {
        if (!user(x,"GetIconInfo",{it.handle,info})) return;
        const auto mask = x.m.read<Va>(info+16), color = x.m.read<Va>(info+24);
        std::tie(it.columns,it.rows) = bitmap_size(color ? color : mask);
        if (!color) it.rows /= 2;
        if (mask) gdi32(x,"DeleteObject",{mask});
        if (color) gdi32(x,"DeleteObject",{color});
    } else if (it.type == enhanced) {
        if (!gdi32(x,"GetEnhMetaFileHeader",{it.handle,100,info})) return;
        it.width = x.m.read<std::int32_t>(info+32)-x.m.read<std::int32_t>(info+24); // rclFrame
        it.height = x.m.read<std::int32_t>(info+36)-x.m.read<std::int32_t>(info+28);
        return;
    } else return;
    const auto [across,down] = resolution(x);
    it.width = scaled(it.columns,2540,across);
    it.height = scaled(it.rows,2540,down);
}

// Decode a picture file. `side` is the icon size asked for, if any.
Dword decode(Context& x, Picture& it, Bytes file, int side) {
    Local local(x);
    if (file.size() < 2) return failed;
    if (file[0] == 'B' && file[1] == 'M') {
        it.type = bitmap;
        it.handle = load_dib(x,file);
        if (it.handle == ~Va{}) {
            imaging::Surface surface;
            imaging::decode_bmp(file,surface);
            it.handle = load_surface(x,surface);
        }
    } else if (file[0] == 0xff && file[1] == 0xd8) {
        imaging::Surface surface;
        if (imaging::decode_jpeg(file,surface) != imaging::Decode::Success) return failed;
        it.type = bitmap;
        it.handle = load_surface(x,surface);
    } else if (file[0] == 'G' && file[1] == 'I') {
        auto image = read_gif(file);
        if (!image) return failed;
        auto& colors = image->colors;
        if (image->transparent >= 0 && std::size_t(image->transparent) < colors.size()) {
            // Drawing leaves this colour out, so no other entry may have it.
            auto& gone = colors[image->transparent];
            const auto taken = [&] {
                for (std::size_t i = 0; i < colors.size(); ++i) if (int(i) != image->transparent && colors[i] == gone) return true;
                return false;
            };
            while (taken()) if (!++gone[0]) if (!++gone[1]) ++gone[2];
            it.transparent = Dword{gone[2]} | Dword{gone[1]} << 8 | Dword{gone[0]} << 16;
        }
        Header header;
        header.width = int(image->width);
        header.height = int(image->height);
        header.bits = colors.size() <= 2 ? 1 : colors.size() <= 16 ? 4 : 8;
        colors.resize(std::size_t{1} << header.bits);
        Bytes info(40+colors.size()*4);
        std::memcpy(info.data(),&header,40);
        std::memcpy(info.data()+40,colors.data(),colors.size()*4);
        const std::size_t pitch = (std::size_t{image->width}*header.bits+31)/32*4;
        Bytes rows(pitch*image->height);
        for (unsigned y = 0; y < image->height; ++y)
            for (unsigned column = 0; column < image->width; ++column) {
                const auto bit = column*header.bits;
                const auto color = image->pixels[std::size_t{y}*image->width+column] & ((1u << header.bits)-1);
                rows[pitch*(image->height-1-y)+bit/8] |= std::uint8_t(color << (8-header.bits-bit%8));
            }
        it.type = bitmap;
        it.handle = section(x,info,rows.data(),rows.size());
    } else if (at<Dword>(file,0) == 0x00010000 || at<Dword>(file,0) == 0x00020000) {
        const auto count = at<std::uint16_t>(file,4);
        const bool cursor = file[2] == 2;
        if (!side) side = int(user(x,"GetSystemMetrics",{11})); // SM_CXICON
        // The image whose size is nearest, then the one with most colours.
        std::size_t best = 0;
        long score = 1L << 30;
        for (std::size_t i = 0; i < count; ++i) {
            const auto entry = 6+i*16;
            const auto offset = at<Dword>(file,entry+12), size = at<Dword>(file,entry+8);
            if (entry+16 > file.size() || !size || Va{offset}+size > file.size()) continue;
            const int width = file[entry] ? file[entry] : 256;
            const int depth = cursor ? 0 : at<std::uint16_t>(file,offset) == 40 ? at<std::uint16_t>(file,offset+14) : 32;
            const long value = std::abs(width-side)*64L+(64-depth);
            if (value < score) { score = value; best = entry; }
        }
        if (!best) return failed;
        const auto offset = at<Dword>(file,best+12), size = at<Dword>(file,best+8);
        Bytes image;
        if (cursor) image.insert(image.end(),file.begin()+best+4,file.begin()+best+8); // the hot spot
        image.insert(image.end(),file.begin()+offset,file.begin()+offset+size);
        it.type = icon;
        it.handle = user(x,"CreateIconFromResourceEx",{local.bytes(image.data(),image.size()),image.size(),cursor ? 0u : 1u,0x30000,0,0,0});
    } else if (at<Dword>(file,0) == 0x9ac6cdd7 && file.size() > 22) {
        const auto box = at<std::array<std::int16_t,4>>(file,6);
        const auto inch = at<std::uint16_t>(file,14);
        if (!inch) return failed;
        it.type = metafile;
        it.handle = gdi32(x,"SetMetaFileBitsEx",{file.size()-22,local.bytes(file.data()+22,file.size()-22)});
        it.width = scaled(box[2]-box[0],2540,inch);
        it.height = scaled(box[3]-box[1],2540,inch);
    } else if (at<Dword>(file,0) == 1 && at<Dword>(file,40) == 0x464d4520) {
        it.type = enhanced;
        it.handle = gdi32(x,"SetEnhMetaFileBits",{file.size(),local.bytes(file.data(),file.size())});
    } else return failed;
    if (!it.handle) return failed;
    it.own = true;
    it.file = std::move(file);
    measure(x,it);
    return ok;
}

// The rest of a stream or `size` bytes of it, with or without the headers
// that a saved picture has; copies of the header may repeat.
Dword load(Context& x, Picture& it, Va stream, Dword size, int side = 0) {
    Bytes head;
    auto hr = read_stream(x,stream,8,head);
    if (bad(hr)) return hr;
    if (head.size() < 8) return failed;
    std::optional<std::size_t> total;
    if (size) total = size;
    while (at<Dword>(head,0) == 0x0000746c) {
        total = at<Dword>(head,4);
        if (!*total) { it.type = none; return ok; }
        head.clear();
        hr = read_stream(x,stream,std::min<std::size_t>(8,*total),head);
        if (bad(hr)) return hr;
        if (hr != ok) return failed;
    }
    Bytes rest;
    if (!total || *total > head.size()) {
        hr = read_stream(x,stream,total ? std::optional(*total-head.size()) : std::nullopt,rest);
        if (bad(hr)) return hr;
    }
    head.insert(head.end(),rest.begin(),rest.end());
    return decode(x,it,std::move(head),side);
}

// The file form of a picture that was not loaded from one.
std::optional<Bytes> encode(Context& x, const Picture& it) {
    Local local(x);
    Bytes out;
    const auto append = [&](const auto& value) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
        out.insert(out.end(),bytes,bytes+sizeof(value));
    };
    // The pixels of a bitmap in `bits` per pixel: header, colours, rows.
    const auto dib = [&](Va handle, std::uint16_t bits, Header& header, Bytes& info, Bytes& rows) {
        Canvas canvas(x);
        const auto object = local.room(32);
        if (!gdi32(x,"GetObjectW",{handle,32,object})) return false;
        header = {};
        header.width = x.m.read<std::int32_t>(object+4);
        header.height = std::abs(x.m.read<std::int32_t>(object+8));
        header.bits = bits ? bits : x.m.read<std::uint16_t>(object+18);
        if (header.bits > 8) header.bits = bits == 32 ? 32 : 24;
        const auto colors = header.bits <= 8 ? 4u << header.bits : 0u;
        rows.assign(std::size_t((std::int64_t{header.width}*header.bits+31)/32*4)*header.height,0);
        const auto about = local.bytes(&header,40,40+1024), data = local.room(rows.size());
        if (!gdi32(x,"GetDIBits",{canvas.dc,handle,0,Va(header.height),data,about,0})) return false;
        info.resize(40+colors);
        x.m.read(about,info.data(),info.size());
        const std::array<Dword,6> plain{0,Dword(rows.size()),0,0,0,0}; // BI_RGB, every colour in use
        std::memcpy(info.data()+16,plain.data(),24);
        x.m.read(data,rows.data(),rows.size());
        return true;
    };
    Header header;
    Bytes info, rows;
    switch (it.type) {
    case bitmap: {
        if (!dib(it.handle,0,header,info,rows)) return std::nullopt;
        const auto start = Dword(14+info.size());
        append(std::uint16_t{0x4d42});
        append(Dword(start+rows.size()));
        append(Dword{0});
        append(start);
        out.insert(out.end(),info.begin(),info.end());
        out.insert(out.end(),rows.begin(),rows.end());
        return out;
    }
    case icon: {
        const auto about = local.room(32);
        if (!user(x,"GetIconInfo",{it.handle,about})) return std::nullopt;
        const auto mask = x.m.read<Va>(about+16), color = x.m.read<Va>(about+24);
        Header flat;
        Bytes flat_info, bits;
        const bool good = dib(mask,1,flat,flat_info,bits) && (!color || dib(color,32,header,info,rows));
        if (mask) gdi32(x,"DeleteObject",{mask});
        if (color) gdi32(x,"DeleteObject",{color});
        if (!good) return std::nullopt;
        if (!color) { // one bitmap holds both halves
            header = flat;
            info = flat_info;
            rows = std::move(bits);
            header.height /= 2;
        } else rows.insert(rows.end(),bits.begin(),bits.end());
        const std::int32_t both = header.height*2;
        std::memcpy(info.data()+8,&both,4);
        append(Dword{0x00010000});
        append(std::uint16_t{1});
        append(std::array<std::uint8_t,4>{std::uint8_t(header.width),std::uint8_t(header.height),0,0});
        append(std::uint16_t{1});
        append(header.bits);
        append(Dword(info.size()+rows.size()));
        append(Dword{22});
        out.insert(out.end(),info.begin(),info.end());
        out.insert(out.end(),rows.begin(),rows.end());
        return out;
    }
    case metafile: case enhanced: {
        const auto name = it.type == metafile ? "GetMetaFileBitsEx" : "GetEnhMetaFileBits";
        const auto size = Dword(gdi32(x,name,{it.handle,0,0}));
        if (!size) return std::nullopt;
        const auto data = local.room(size);
        gdi32(x,name,{it.handle,size,data});
        if (it.type == metafile) {
            std::array<std::uint16_t,11> head{0xcdd7,0x9ac6,0,0,0,std::uint16_t(it.width*2/5),std::uint16_t(it.height*2/5),1016,0,0,0};
            for (unsigned i = 0; i < 10; ++i) head[10] ^= head[i];
            append(head);
        }
        const auto start = out.size();
        out.resize(start+size);
        x.m.read(data,out.data()+start,size);
        return out;
    }
    default: return Bytes{};
    }
}

Dword render(Context& x, const Picture& it, Va dc, const std::array<int,4>& to, const std::array<int,4>& from) {
    if (!to[2] || !to[3] || !from[2] || !from[3]) return bad_property;
    const auto arg = [](int value) { return Va(std::int64_t{value}); };
    switch (it.type) {
    case bitmap: {
        // The source is in HIMETRIC from the bottom left.
        const auto left = scaled(from[0],it.columns,it.width), wide = scaled(from[2],it.columns,it.width);
        const auto top = scaled(it.height-from[1],it.rows,it.height), high = scaled(-std::int64_t{from[3]},it.rows,it.height);
        if (!wide || !high) return ok;
        Canvas canvas(x);
        const auto before = gdi32(x,"SelectObject",{canvas.dc,it.handle});
        const auto mode = gdi32(x,"SetStretchBltMode",{dc,3}); // COLORONCOLOR
        const auto done = it.transparent
            ? CoreOps::invoke(x,"msimg32.dll","TransparentBlt",{dc,arg(to[0]),arg(to[1]),arg(to[2]),arg(to[3]),canvas.dc,arg(left),arg(top),arg(wide),arg(high),*it.transparent})
            : gdi32(x,"StretchBlt",{dc,arg(to[0]),arg(to[1]),arg(to[2]),arg(to[3]),canvas.dc,arg(left),arg(top),arg(wide),arg(high),0xcc0020});
        if (mode) gdi32(x,"SetStretchBltMode",{dc,mode});
        gdi32(x,"SelectObject",{canvas.dc,before});
        return done ? ok : failed;
    }
    case icon:
        return user(x,"DrawIconEx",{dc,arg(to[0]),arg(to[1]),it.handle,arg(to[2]),arg(to[3]),0,0,3}) ? ok : failed;
    case metafile: {
        const auto saved = gdi32(x,"SaveDC",{dc});
        gdi32(x,"SetMapMode",{dc,8}); // MM_ANISOTROPIC
        gdi32(x,"SetViewportOrgEx",{dc,arg(to[0]),arg(to[1]),0});
        gdi32(x,"SetViewportExtEx",{dc,arg(to[2]),arg(to[3]),0});
        const auto done = gdi32(x,"PlayMetaFile",{dc,it.handle});
        gdi32(x,"RestoreDC",{dc,saved});
        return done ? ok : failed;
    }
    case enhanced: {
        Local local(x);
        const std::array<std::int32_t,4> box{to[0],to[1],to[0]+to[2],to[1]+to[3]};
        return gdi32(x,"PlayEnhMetaFile",{dc,it.handle,local.value(box)}) ? ok : failed;
    }
    default: return ok;
    }
}

constexpr std::string_view picture_methods[]{"p.handle","p.palette","p.type","p.width","p.height","p.render","p.set_palette",
    "p.dc","p.select","p.keep","p.set_keep","p.changed","p.save_file","p.attributes"};
constexpr std::string_view dispatch_methods[]{"d.count","d.info","d.names","d.invoke"};
constexpr std::string_view persist_methods[]{"s.class","s.dirty","s.load","s.save","s.size"};
constexpr std::string_view container_methods[]{"c.enumerate","c.find"};
constexpr Guid picture_ids[]{iid_picture}, picture_disp_ids[]{iid_picture_disp,iid_dispatch}, persist_ids[]{iid_persist_stream,iid_persist},
               container_ids[]{iid_connection_points};
constexpr Interface picture_faces[]{{picture_ids,picture_methods},{picture_disp_ids,dispatch_methods},{persist_ids,persist_methods},
                                    {container_ids,container_methods}};
void destroy_picture(Context& x, Va block) {
    drop_points(x,block);
    forget(x,*object_of<Picture>(x,picture_key,block));
    keep<Picture>(x,picture_key,block,nullptr);
}
constexpr Class picture_class{P,picture_faces,destroy_picture};

Dword publish(Context& x, std::shared_ptr<Picture> it, const Guid& id, Va out) {
    const auto block = create(x,picture_class);
    if (!block) return no_memory;
    keep(x,picture_key,block,std::move(it));
    const auto hr = query(x,block,id,out);
    release(x,block);
    return hr;
}

Va create_picture(Context& x) { // OleCreatePictureIndirect(PICTDESC*, riid, own, object**)
    if (!x.arg(3)) return bad_pointer;
    x.m.write<Va>(x.arg(3),0);
    const auto it = std::make_shared<Picture>();
    if (const auto from = x.arg(0)) {
        it->type = x.m.read<std::int32_t>(from+4);
        if (it->type < none || it->type > enhanced) return unexpected;
        it->own = x.arg32(2);
        if (it->type != none) it->handle = x.m.read<Va>(from+8);
        if (it->type == bitmap) it->palette = x.m.read<Va>(from+16);
        if (it->type == metafile) { it->width = x.m.read<std::int32_t>(from+16); it->height = x.m.read<std::int32_t>(from+20); }
        measure(x,*it);
    }
    return publish(x,it,x.m.read<Guid>(x.arg(1)),x.arg(3));
}

// OleLoadPicture(stream, size, run mode, riid, object**) and the form with an
// icon size and LP_* flags before the last argument.
Va load_picture(Context& x) {
    const bool extended = x.name.ends_with("Ex");
    const auto out = x.arg(extended ? 7 : 4);
    if (!out) return bad_pointer;
    x.m.write<Va>(out,0);
    if (!x.arg(0) || !x.arg(3)) return invalid;
    const auto it = std::make_shared<Picture>();
    if (const auto hr = load(x,*it,x.arg(0),x.arg32(1),extended ? int(x.arg32(4)) : 0); bad(hr)) return hr;
    it->keep = !x.arg32(2);
    return publish(x,it,x.m.read<Guid>(x.arg(3)),out);
}

std::optional<Bytes> read_file(Context& x, const String& path) {
    Local local(x);
    const auto file = CoreOps::invoke(x,K,"CreateFileW",{local.text(path),0x80000000,1,0,3,0,0});
    if (file == ~Va{}) return std::nullopt;
    const auto size = Dword(CoreOps::invoke(x,K,"GetFileSize",{file,0}));
    Bytes data(size < (256u << 20) ? size : 0);
    const auto buffer = local.room(data.size()+16), count = local.room(8);
    if (!CoreOps::invoke(x,K,"ReadFile",{file,buffer,data.size(),count,0})) data.clear();
    CoreOps::invoke(x,K,"CloseHandle",{file});
    if (!data.empty()) x.m.read(buffer,data.data(),data.size());
    return data;
}

Va load_path(Context& x) { // OleLoadPicturePath(path or URL, unknown, 0, color, riid, object**)
    constexpr Dword unknown_protocol = 0x800c000d, missing = 0x800c0005, download_failed = 0x800c0008;
    if (!x.arg(0) || !x.arg(5)) return invalid;
    x.m.write<Va>(x.arg(5),0);
    auto path = x.c.wide(x.arg(0));
    if (path.empty()) return unknown_protocol;
    if (!x.arg(4)) return invalid;
    const auto colon = path.find(u':');
    if (colon != String::npos && colon > 1) {
        if (!service::same(path.substr(0,colon),u"file")) return service::same(path.substr(0,4),u"http") ? download_failed : unknown_protocol;
        Local local(x);
        const auto out = local.room(2088);
        x.m.write<Dword>(out,1024);
        if (const auto hr = Dword(CoreOps::invoke(x,"shlwapi.dll","PathCreateFromUrlW",{x.arg(0),out+8,out,0})); bad(hr)) return hr;
        path = x.c.wide(out+8);
    }
    auto file = read_file(x,path);
    if (!file) return missing;
    const auto it = std::make_shared<Picture>();
    if (const auto hr = decode(x,*it,std::move(*file),0); bad(hr)) return hr;
    return publish(x,it,x.m.read<Guid>(x.arg(4)),x.arg(5));
}

Va load_file(Context& x) { // OleLoadPictureFile(VARIANT, dispatch**); Ex(VARIANT, width, height, flags, dispatch**)
    constexpr Dword access_error = 0x800a004b, file_missing = 0x800a0035;
    const bool extended = x.name.ends_with("Ex");
    const auto out = x.arg(extended ? 4 : 1);
    if (!out) return bad_pointer;
    x.m.write<Va>(out,0);
    if (x.m.read<std::uint16_t>(x.arg(0)) != 8) return file_missing;
    const auto name = x.m.read<Va>(x.arg(0)+8);
    const auto path = name ? x.c.wide(name) : String();
    const auto it = std::make_shared<Picture>();
    if (path.empty()) it->type = none;
    else {
        auto file = read_file(x,path);
        if (!file) return x.c.error() == 2 ? file_missing : access_error;
        if (bad(decode(x,*it,std::move(*file),extended ? int(x.arg32(1)) : 0))) return Dword{0x800a01e1}; // CTL_E_INVALIDPICTURE
    }
    return publish(x,it,iid_dispatch,out);
}

Va save_file(Context& x) { // OleSavePictureFile(dispatch, name)
    if (!x.arg(0) || !x.arg(1)) return invalid;
    Va object{};
    if (bad(com_query(x,x.arg(0),iid_picture,object))) return Dword{0x800a017c};
    Local local(x);
    const auto out = local.room(16);
    auto hr = Dword(CoreOps::invoke(x,"shlwapi.dll","SHCreateStreamOnFileEx",{x.arg(1),0x1001,0x80,1,0,out}));
    if (!bad(hr)) {
        const auto stream = x.m.read<Va>(out);
        hr = call(x,object,15,stream,1,out+8);
        com_release(x,stream);
    }
    com_release(x,object);
    return hr;
}

// ---- Fonts -----------------------------------------------------------------

struct Font {
    String name;
    std::int64_t size{};         // ten-thousandths of a point
    int weight{400}, charset{};
    bool italic{}, underline{}, strike{};
    Dword logical{}, himetric{};
    Va handle{};
    bool stale{true}, dirty{};
};
// Realized fonts are shared; a count covers the objects and the callers.
struct Realized {
    struct Entry { std::array<std::uint8_t,92> face{}; int count{}; };
    std::map<Va,Entry> list;
    int objects{};
};
constexpr const char* font_key = "ole.fonts";
constexpr const char* realized_key = "ole.fonts.realized";
std::shared_ptr<Font> font(Context& x) { return object_of<Font>(x,font_key,self(x)); }

void drop_realized(Context& x, Va handle) {
    const bool last = CoreOps::with_state<Realized>(x,realized_key,[&](Realized& s) {
        const auto it = s.list.find(handle);
        // One that a caller released too often stays until the last font goes.
        if (it == s.list.end() || !it->second.count || --it->second.count) return false;
        s.list.erase(it);
        return true;
    });
    if (last) gdi32(x,"DeleteObject",{handle});
}

Dword realize(Context& x, Font& it) {
    if (!it.stale && it.handle) return ok;
    // Points to HIMETRIC to the units that SetRatio describes.
    const auto dots = it.logical ? it.logical : Dword(resolution(x).second);
    const auto per = it.himetric ? it.himetric : 2540u;
    std::array<std::uint8_t,92> face{};
    const auto height = -std::int32_t(std::llround(double(it.size)/10000*2540/72*dots/per));
    std::memcpy(face.data(),&height,4);
    const std::int32_t weight = it.weight;
    std::memcpy(face.data()+16,&weight,4);
    face[20] = it.italic;
    face[21] = it.underline;
    face[22] = it.strike;
    face[23] = std::uint8_t(it.charset);
    const auto name = it.name.substr(0,31);
    std::memcpy(face.data()+28,name.data(),name.size()*2);
    auto handle = CoreOps::with_state<Realized>(x,realized_key,[&](Realized& s) {
        for (auto& [known,entry] : s.list) if (entry.face == face) return ++entry.count, known;
        return Va{};
    });
    if (!handle) {
        Local local(x);
        handle = gdi32(x,"CreateFontIndirectW",{local.value(face)});
        if (!handle) return failed;
        CoreOps::with_state<Realized>(x,realized_key,[&](Realized& s) { return s.list[handle] = {face,1}, 0; });
    }
    if (it.handle) drop_realized(x,it.handle);
    it.handle = handle;
    it.stale = false;
    return ok;
}

struct Property { const char16_t* name; Dword id; unsigned type; };
constexpr Property font_properties[]{{u"Name",0,8},{u"Size",2,6},{u"Bold",3,11},{u"Italic",4,11},{u"Underline",5,11},
                                     {u"Strikethrough",6,11},{u"Weight",7,2},{u"Charset",8,2}};
constexpr Property picture_properties[]{{u"Handle",0,3},{u"hPal",2,3},{u"Type",3,2},{u"Width",4,3},{u"Height",5,3},{u"Render",6,0}};

// Tell the sinks that a property has a new value.
void changed(Context& x, Va block, Dword id) {
    for (const auto sink : sinks(x,block,iid_property_notify)) call(x,sink,3,id);
    const auto events = sinks(x,block,iid_font_events);
    if (events.empty()) return;
    const auto* name = u"";
    for (const auto& property : font_properties) if (property.id == id) name = property.name;
    Local local(x);
    const auto text = automation(x,"SysAllocString",{local.text(name)});
    const std::array<Va,3> argument{8,text,0};
    const std::array<Va,3> parameters{local.value(argument),0,1};
    const auto list = local.value(parameters), null = local.room(16), result = local.room(24);
    x.m.write(null,Guid{});
    x.m.write(result,std::array<Va,3>{});
    for (const auto sink : events) call(x,sink,6,9,null,0,1,list,result,0,0); // DISPID_FONT_CHANGED
    automation(x,"SysFreeString",{text});
}

// A property of a font from a value already of its type. BSTRs are borrowed.
Dword assign(Context& x, Va block, Font& it, Dword id, Va value) {
    switch (id) {
    case 0:
        if (!value) return bad_property;
        it.name = x.c.wide(value);
        break;
    case 2: it.size = std::int64_t(value); break;
    case 3: it.weight = value & 0xffff ? 700 : 400; break;
    case 4: it.italic = value & 0xffff; break;
    case 5: it.underline = value & 0xffff; break;
    case 6: it.strike = value & 0xffff; break;
    case 7: it.weight = std::int16_t(value); break;
    case 8: it.charset = std::int16_t(value); break;
    default: return member_missing;
    }
    it.stale = it.dirty = true;
    changed(x,block,id);
    return ok;
}
std::int64_t number(const Font& it, Dword id) {
    switch (id) {
    case 2: return it.size;
    case 3: return it.weight > 550;
    case 4: return it.italic;
    case 5: return it.underline;
    case 6: return it.strike;
    case 7: return it.weight;
    default: return it.charset;
    }
}
Va new_string(Context& x, const String& text) {
    Local local(x);
    return automation(x,"SysAllocStringLen",{local.text(text),text.size()});
}

constexpr std::string_view font_methods[]{"f.get.0","f.put.0","f.get.2","f.put.2","f.get.3","f.put.3","f.get.4","f.put.4","f.get.5","f.put.5",
    "f.get.6","f.put.6","f.get.7","f.put.7","f.get.8","f.put.8","f.handle","f.clone","f.equal","f.ratio","f.metrics","f.add","f.release","f.dc"};
constexpr std::string_view bag_methods[]{"s.class","b.new","b.load","b.save"};
constexpr Guid font_ids[]{iid_font}, font_disp_ids[]{iid_font_disp,iid_dispatch}, bag_ids[]{iid_property_bag};
constexpr Interface font_faces[]{{font_ids,font_methods},{font_disp_ids,dispatch_methods},{persist_ids,persist_methods},
                                 {container_ids,container_methods},{bag_ids,bag_methods}};
void destroy_font(Context& x, Va block) {
    drop_points(x,block);
    if (const auto handle = object_of<Font>(x,font_key,block)->handle) drop_realized(x,handle);
    keep<Font>(x,font_key,block,nullptr);
    const auto rest = CoreOps::with_state<Realized>(x,realized_key,[](Realized& s) {
        std::vector<Va> out;
        if (--s.objects) return out;
        for (const auto& [handle,entry] : s.list) out.push_back(handle);
        s.list.clear();
        return out;
    });
    for (const auto handle : rest) gdi32(x,"DeleteObject",{handle});
}
constexpr Class font_class{P,font_faces,destroy_font};

Dword publish(Context& x, std::shared_ptr<Font> it, const Guid& id, Va out) {
    const auto block = create(x,font_class);
    if (!block) return no_memory;
    CoreOps::with_state<Realized>(x,realized_key,[](Realized& s) { return ++s.objects; });
    keep(x,font_key,block,std::move(it));
    const auto hr = query(x,block,id,out);
    release(x,block);
    return hr;
}

Va create_font(Context& x) { // OleCreateFontIndirect(FONTDESC*, riid, object**)
    if (!x.arg(2)) return bad_pointer;
    x.m.write<Va>(x.arg(2),0);
    const auto it = std::make_shared<Font>();
    it->name = u"MS Sans Serif";
    it->size = 80000;
    if (const auto from = x.arg(0)) {
        const auto name = x.m.read<Va>(from+8);
        if (!name) return bad_property;
        it->name = x.c.wide(name);
        it->size = x.m.read<std::int64_t>(from+16);
        it->weight = x.m.read<std::int16_t>(from+24);
        it->charset = x.m.read<std::int16_t>(from+26);
        it->italic = x.m.read<Dword>(from+28);
        it->underline = x.m.read<Dword>(from+32);
        it->strike = x.m.read<Dword>(from+36);
    }
    return publish(x,it,x.m.read<Guid>(x.arg(1)),x.arg(2));
}

// ---- What both share -------------------------------------------------------

bool is_font(Context& x) {
    for (unsigned i = 1; i < std::size(font_faces); ++i) if (is(x,x.arg(0),font_class,i)) return true;
    return false;
}

// Type information that lists the properties, made once per class.
Va type_info(Context& x) { // GetTypeInfo(index, locale, info**)
    if (!x.arg(3)) return bad_pointer;
    x.m.write<Va>(x.arg(3),0);
    if (x.arg32(1)) return Dword{0x8002000b}; // DISP_E_BADINDEX
    const auto list = is_font(x) ? std::span<const Property>(font_properties) : std::span<const Property>(picture_properties);
    struct Infos { std::map<const Property*,Va> list; };
    auto info = CoreOps::with_state<Infos>(x,"ole.typeinfo",[&](Infos& s) { return s.list[list.data()]; });
    if (!info) {
        // INTERFACEDATA of METHODDATA; the names and lists must outlive it.
        service::Block block(16);
        const auto rows = block.reserve(list.size()*40);
        block.link(0,rows);
        block.put<Dword>(8,Dword(list.size()));
        for (std::size_t i = 0; i < list.size(); ++i) {
            const auto row = rows+i*40;
            block.string(row,list[i].name);
            block.put<Dword>(row+16,list[i].id);
            block.put<Dword>(row+20,Dword(i));      // position in the vtable
            block.put<Dword>(row+24,4);             // CC_STDCALL
            block.put<Dword>(row+28,0);
            block.put<std::uint16_t>(row+32,list[i].type ? 2 : 1);
            block.put<std::uint16_t>(row+34,std::uint16_t(list[i].type));
        }
        Local local(x);
        const auto out = local.room(8);
        x.m.write<Va>(out,0);
        const auto data = block.local(x);
        if (const auto hr = Dword(automation(x,"CreateDispTypeInfo",{data,x.arg(2),out})); bad(hr)) return hr;
        info = x.m.read<Va>(out);
        CoreOps::with_state<Infos>(x,"ole.typeinfo",[&](Infos& s) { return s.list[list.data()] = info; });
    }
    com_add_ref(x,info);
    x.m.write(x.arg(3),info);
    return ok;
}

Va names(Context& x) { // GetIDsOfNames(iid, names*, count, locale, ids*)
    const auto count = x.arg32(3);
    if (!count || !x.arg(2) || !x.arg(5)) return invalid;
    const auto list = is_font(x) ? std::span<const Property>(font_properties) : std::span<const Property>(picture_properties);
    for (Dword i = 0; i < count; ++i) x.m.write<Dword>(x.arg(5)+4*i,0xffffffff);
    const auto name = x.c.wide(x.m.read<Va>(x.arg(2)));
    for (const auto& property : list)
        if (service::same(property.name,name)) return x.m.write(x.arg(5),property.id), ok;
    return bad_name;
}

// Invoke(id, iid, locale, flags, parameters*, result*, exception*, argument*)
Va invoke_font(Context& x) {
    constexpr unsigned method = 1, get = 2, put = 4;
    const bool of_font = is_font(x);
    const auto id = x.arg32(1);
    const auto flags = x.arg32(4) & 0xffff;
    const auto parameters = x.arg(5), result = x.arg(6);
    if (x.m.read<Guid>(x.arg(2)) != Guid{}) return of_font ? bad_interface : bad_name;
    const auto count = parameters ? x.m.read<Dword>(parameters+16) : 0;
    const auto argument = [&](Dword index) { return x.m.read<Va>(parameters)+24*index; };
    const Property* property = nullptr;
    for (const auto& known : of_font ? std::span<const Property>(font_properties) : std::span<const Property>(picture_properties))
        if (known.id == id) property = &known;
    if (!property) return member_missing;
    const auto block = self(x);
    if (!of_font && id == 6) { // Render, with the arguments last to first
        if (!(flags & method)) return member_missing;
        if (!parameters) return not_optional;
        if (count != 10) return bad_count;
        for (Dword i = 0; i < 10; ++i) if (x.m.read<std::uint16_t>(argument(i)) != 3) return type_mismatch;
        const auto value = [&](Dword i) { return x.m.read<std::int32_t>(argument(9-i)+8); };
        return render(x,*picture(x),Dword(value(0)),{value(1),value(2),value(3),value(4)},{value(5),value(6),value(7),value(8)});
    }
    if (flags & put) {
        if (!parameters) return not_optional;
        if (count != 1) return bad_count;
        if (!of_font && id != 2) return member_missing;
        Local local(x);
        const auto value = local.room(24);
        x.m.write(value,std::array<Va,3>{});
        if (const auto hr = Dword(automation(x,"VariantChangeTypeEx",{value,argument(0),0x400,0,property->type})); bad(hr)) return hr;
        Dword hr = ok;
        if (of_font) hr = assign(x,block,*font(x),id,x.m.read<Va>(value+8));
        else if (const auto it = picture(x); it->type != bitmap) hr = failed;
        else it->palette = x.m.read<Dword>(value+8);
        automation(x,"VariantClear",{value});
        return hr;
    }
    if (!(flags & get)) return member_missing;
    if (!result || (!of_font && !parameters)) return not_optional;
    if (!of_font && count) return bad_count;
    std::array<Va,3> value{property->type,0,0};
    if (of_font) {
        const auto it = font(x);
        value[1] = id ? Va(number(*it,id)) : new_string(x,it->name);
        if (property->type == 11) value[1] = value[1] ? 0xffff : 0; // VARIANT_TRUE
        if (property->type == 2) value[1] &= 0xffff;
    } else {
        const auto it = picture(x);
        const Va fields[]{it->handle,0,it->palette,Va(it->type) & 0xffff,Dword(it->width),Dword(it->height)};
        value[1] = Dword(fields[id]);
    }
    x.m.write(result,value);
    return ok;
}

Bytes font_bytes(const Font& it) { // [MS-OFORMS] StdFont
    const auto name = service::narrow(it.name).substr(0,255);
    Bytes out{1,std::uint8_t(it.charset),std::uint8_t(it.charset >> 8),
              std::uint8_t((it.italic ? 2 : 0) | (it.underline ? 4 : 0) | (it.strike ? 8 : 0)),
              std::uint8_t(it.weight),std::uint8_t(it.weight >> 8)};
    for (int i = 0; i < 4; ++i) out.push_back(std::uint8_t(it.size >> 8*i));
    out.push_back(std::uint8_t(name.size()));
    out.insert(out.end(),name.begin(),name.end());
    return out;
}

// The file of a picture; the original when the object still has it.
std::optional<Bytes> picture_bytes(Context& x, const Picture& it) {
    if (!it.file.empty()) return it.file;
    return encode(x,it);
}

Va save_stream(Context& x) { // Save(stream, clear dirty)
    if (!x.arg(1)) return invalid;
    if (is_font(x)) {
        const auto it = font(x);
        const auto hr = write_stream(x,x.arg(1),font_bytes(*it));
        if (!bad(hr) && x.arg32(2)) it->dirty = false;
        return hr;
    }
    const auto it = picture(x);
    const auto file = picture_bytes(x,*it);
    if (!file) return failed;
    Bytes out{'l','t',0,0};
    const auto size = Dword(file->size());
    for (int i = 0; i < 4; ++i) out.push_back(std::uint8_t(size >> 8*i));
    out.insert(out.end(),file->begin(),file->end());
    const auto hr = write_stream(x,x.arg(1),out);
    if (!bad(hr) && x.arg32(2)) it->dirty = false;
    return hr;
}

Va load_stream(Context& x) {
    if (!x.arg(1)) return invalid;
    if (!is_font(x)) {
        const auto it = picture(x);
        forget(x,*it);
        return load(x,*it,x.arg(1),0);
    }
    Bytes head, name;
    if (const auto hr = read_stream(x,x.arg(1),11,head); bad(hr)) return hr;
    if (head.size() < 11 || head[0] != 1) return failed;
    if (const auto hr = read_stream(x,x.arg(1),head[10],name); bad(hr)) return hr;
    const auto it = font(x);
    it->charset = at<std::int16_t>(head,1);
    it->italic = head[3] & 2;
    it->underline = head[3] & 4;
    it->strike = head[3] & 8;
    it->weight = at<std::int16_t>(head,4);
    it->size = at<Dword>(head,6);
    it->name = service::widen({reinterpret_cast<const char*>(name.data()),name.size()});
    it->stale = true;
    it->dirty = false;
    return ok;
}

// The property bag form: IPropertyBag::Read(name, VARIANT*, log) and Write.
Va bag(Context& x, bool saving) {
    if (!x.arg(1)) return bad_pointer;
    const auto it = font(x);
    Local local(x);
    const auto value = local.room(24);
    for (const auto& property : font_properties) {
        const auto name = local.text(property.name);
        std::array<Va,3> data{property.type,0,0};
        if (saving) {
            data[1] = property.id ? Va(number(*it,property.id)) : new_string(x,it->name);
            if (property.type == 11) data[1] = data[1] ? 0xffff : 0;
        }
        x.m.write(value,data);
        const auto hr = saving ? call(x,x.arg(1),4,name,value) : call(x,x.arg(1),3,name,value,x.arg(2));
        if (saving && bad(hr)) return hr;
        if (!saving && !bad(hr) && !bad(Dword(automation(x,"VariantChangeTypeEx",{value,value,0x400,0,property.type}))))
            assign(x,self(x),*it,property.id,x.m.read<Va>(value+8));
        automation(x,"VariantClear",{value});
    }
    return ok;
}

template <class Value> Va give(Context& x, Value value, unsigned index = 1) {
    if (!x.arg(index)) return bad_pointer;
    x.m.write(x.arg(index),value);
    return ok;
}
Dword name_id(std::string_view name) { return Dword(name.back()-'0'); }

Va put_font(Context& x) {
    const auto id = name_id(x.name);
    const auto block = self(x);
    const auto it = font(x);
    // BOOL arguments, unlike VARIANT_BOOL, may have bits in the upper half only.
    const auto value = id >= 3 && id <= 6 ? Va(x.arg32(1) != 0) : x.arg(1);
    return assign(x,block,*it,id,value);
}
Va get_font(Context& x) {
    const auto id = name_id(x.name);
    if (!x.arg(1)) return bad_pointer;
    const auto it = font(x);
    if (!id) return give(x,new_string(x,it->name));
    const auto value = number(*it,id);
    return id == 2 ? give(x,value) : id >= 7 ? give(x,std::int16_t(value)) : give(x,Dword(value));
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::pictures() {
    static constexpr Entry table[]{
        {A,"OleCreatePictureIndirect",create_picture},{A,"OleLoadPicture",load_picture},{A,"OleLoadPictureEx",load_picture},
        {A,"OleLoadPicturePath",load_path},{A,"OleLoadPictureFile",load_file},{A,"OleLoadPictureFileEx",load_file},
        {A,"OleSavePictureFile",save_file},{A,"OleCreateFontIndirect",create_font},
        // Property pages belong to controls; there is no frame to show them in.
        {A,"OleCreatePropertyFrame",[](Context&) -> Va { return not_implemented; }},
        {A,"OleCreatePropertyFrameIndirect",[](Context&) -> Va { return not_implemented; }},
        // https://learn.microsoft.com/windows/win32/api/olectl/nf-olectl-oletranslatecolor
        {A,"OleTranslateColor",[](Context& x) -> Va { // (OLE_COLOR, palette, COLORREF*)
            auto color = x.arg32(0);
            switch (color >> 24) {
            case 0: if (x.arg(1)) color |= 0x02000000; break;
            case 1: {
                Local local(x);
                if (x.arg(1) && !gdi32(x,"GetPaletteEntries",{x.arg(1),color & 0xffff,1,local.room(8)})) return invalid;
                break;
            }
            case 2: break;
            case 0x80:
                if ((color & 0xffffff) > 30) return invalid;
                color = Dword(user(x,"GetSysColor",{color & 0xff}));
                if (x.arg(1)) color |= 0x02000000;
                break;
            default: return invalid;
            }
            if (x.arg(2)) x.m.write(x.arg(2),color);
            return ok;
        }},
        // For CoCreateInstance: (first half of the IID, second half, object**)
        {P,"new.picture",[](Context& x) -> Va {
            Guid id;
            const std::array<Va,2> halves{x.arg(0),x.arg(1)};
            std::memcpy(id.data(),halves.data(),16);
            return publish(x,std::make_shared<Picture>(),id,x.arg(2));
        }},
        {P,"new.font",[](Context& x) -> Va {
            Guid id;
            const std::array<Va,2> halves{x.arg(0),x.arg(1)};
            std::memcpy(id.data(),halves.data(),16);
            const auto it = std::make_shared<Font>();
            it->name = u"MS Sans Serif";
            it->size = 80000;
            return publish(x,it,id,x.arg(2));
        }},

        {P,"p.handle",[](Context& x) -> Va { return give(x,Dword(picture(x)->handle)); }},
        {P,"p.palette",[](Context& x) -> Va {
            if (!x.arg(1)) return bad_pointer;
            const auto it = picture(x);
            return it->type == bitmap ? give(x,Dword(it->palette)) : failed;
        }},
        {P,"p.type",[](Context& x) -> Va { return give(x,std::int16_t(picture(x)->type)); }},
        {P,"p.width",[](Context& x) -> Va { return give(x,picture(x)->width); }},
        {P,"p.height",[](Context& x) -> Va { return give(x,picture(x)->height); }},
        {P,"p.render",[](Context& x) -> Va {
            const auto value = [&](unsigned i) { return int(x.arg32(i)); };
            return render(x,*picture(x),x.arg(1),{value(2),value(3),value(4),value(5)},{value(6),value(7),value(8),value(9)});
        }},
        {P,"p.set_palette",[](Context& x) -> Va {
            const auto it = picture(x);
            if (it->type != bitmap) return failed;
            it->palette = x.arg32(1);
            changed(x,self(x),2);
            return ok;
        }},
        {P,"p.dc",[](Context& x) -> Va { return give(x,picture(x)->dc); }},
        {P,"p.select",[](Context& x) -> Va { // SelectPicture(dc, old dc*, old bitmap*)
            const auto it = picture(x);
            if (it->type != bitmap) return failed;
            const auto old = gdi32(x,"SelectObject",{x.arg(1),it->handle});
            if (!old) return failed;
            if (x.arg(2)) x.m.write(x.arg(2),it->dc);
            if (x.arg(3)) x.m.write(x.arg(3),Dword(old));
            it->dc = x.arg(1);
            return ok;
        }},
        {P,"p.keep",[](Context& x) -> Va { return give(x,Dword(picture(x)->keep)); }},
        {P,"p.set_keep",[](Context& x) -> Va { picture(x)->keep = x.arg32(1); return ok; }},
        {P,"p.changed",[](Context& x) -> Va {
            const auto it = picture(x);
            it->file.clear();
            it->dirty = true;
            changed(x,self(x),0);
            return ok;
        }},
        {P,"p.save_file",[](Context& x) -> Va { // SaveAsFile(stream, from memory, size*)
            const auto it = picture(x);
            if (it->type == none || it->type == uninitialized) return ok;
            if (!x.arg(1)) return invalid;
            if (!x.arg32(2) && (!it->keep || it->file.empty())) return failed;
            const auto file = picture_bytes(x,*it);
            if (!file) return failed;
            const auto hr = write_stream(x,x.arg(1),*file);
            if (!bad(hr) && x.arg(3)) x.m.write(x.arg(3),Dword(file->size()));
            return hr;
        }},
        {P,"p.attributes",[](Context& x) -> Va { return give(x,Dword(picture(x)->transparent ? 2 : 0)); }}, // PICTURE_TRANSPARENT

        {P,"d.count",[](Context& x) -> Va { return give(x,Dword{1}); }},
        {P,"d.info",type_info},{P,"d.names",names},{P,"d.invoke",invoke_font},

        {P,"s.class",[](Context& x) -> Va { return give(x,is_font(x) ? class_font : class_picture); }},
        {P,"s.dirty",[](Context& x) -> Va { return (is_font(x) ? font(x)->dirty : picture(x)->dirty) ? ok : no; }},
        {P,"s.load",load_stream},{P,"s.save",save_stream},
        {P,"s.size",[](Context& x) -> Va {
            if (!x.arg(1)) return invalid;
            if (is_font(x)) return give(x,Va{font_bytes(*font(x)).size()});
            const auto file = picture_bytes(x,*picture(x));
            return file ? give(x,Va{file->size()+8}) : failed;
        }},

        {P,"c.enumerate",[](Context&) -> Va { return not_implemented; }},
        {P,"c.find",[](Context& x) -> Va { // FindConnectionPoint(iid, point**)
            if (!x.arg(1) || !x.arg(2)) return bad_pointer;
            x.m.write<Va>(x.arg(2),0);
            const auto id = x.m.read<Guid>(x.arg(1));
            if (id != iid_property_notify && !(is_font(x) && id == iid_font_events)) return Dword{0x80040200}; // CONNECT_E_NOCONNECTION
            const auto point = connection_point(x,self(x),3,id);
            return point ? give(x,point,2) : no_memory;
        }},

        {P,"f.get.0",get_font},{P,"f.put.0",put_font},{P,"f.get.2",get_font},{P,"f.put.2",put_font},
        {P,"f.get.3",get_font},{P,"f.put.3",put_font},{P,"f.get.4",get_font},{P,"f.put.4",put_font},
        {P,"f.get.5",get_font},{P,"f.put.5",put_font},{P,"f.get.6",get_font},{P,"f.put.6",put_font},
        {P,"f.get.7",get_font},{P,"f.put.7",put_font},{P,"f.get.8",get_font},{P,"f.put.8",put_font},
        {P,"f.handle",[](Context& x) -> Va {
            if (!x.arg(1)) return bad_pointer;
            const auto it = font(x);
            if (const auto hr = realize(x,*it); bad(hr)) return hr;
            return give(x,it->handle);
        }},
        {P,"f.clone",[](Context& x) -> Va {
            if (!x.arg(1)) return bad_pointer;
            auto copy = std::make_shared<Font>(*font(x));
            copy->handle = 0;
            copy->stale = true;
            return publish(x,std::move(copy),iid_font,x.arg(1));
        }},
        {P,"f.equal",[](Context& x) -> Va {
            if (!x.arg(1)) return bad_pointer;
            if (!is(x,x.arg(1),font_class)) return no;
            const auto a = font(x), b = object_of<Font>(x,font_key,block_of(x,x.arg(1)));
            return service::same(a->name,b->name) && a->size == b->size && a->weight == b->weight && a->charset == b->charset &&
                   a->italic == b->italic && a->underline == b->underline && a->strike == b->strike ? ok : no;
        }},
        {P,"f.ratio",[](Context& x) -> Va { // SetRatio(logical, himetric)
            if (!x.arg32(1) || !x.arg32(2)) return failed;
            const auto it = font(x);
            // One to one stands for the resolution of the screen.
            const bool screen = x.arg32(1) == 1 && x.arg32(2) == 1;
            it->logical = screen ? 0 : x.arg32(1);
            it->himetric = screen ? 0 : x.arg32(2);
            it->stale = true;
            return ok;
        }},
        {P,"f.metrics",[](Context& x) -> Va {
            if (!x.arg(1)) return bad_pointer;
            const auto it = font(x);
            if (const auto hr = realize(x,*it); bad(hr)) return hr;
            Canvas canvas(x);
            const auto old = gdi32(x,"SelectObject",{canvas.dc,it->handle});
            const auto done = gdi32(x,"GetTextMetricsW",{canvas.dc,x.arg(1)});
            gdi32(x,"SelectObject",{canvas.dc,old});
            return done ? ok : failed;
        }},
        {P,"f.add",[](Context& x) -> Va {
            if (!x.arg(1)) return invalid;
            return with_state<Realized>(x,realized_key,[&](Realized& s) {
                const auto it = s.list.find(x.arg(1));
                return it == s.list.end() ? no : (++it->second.count,ok);
            });
        }},
        {P,"f.release",[](Context& x) -> Va {
            if (!x.arg(1)) return invalid;
            return with_state<Realized>(x,realized_key,[&](Realized& s) {
                const auto it = s.list.find(x.arg(1));
                return it == s.list.end() || !it->second.count ? no : (--it->second.count,ok);
            });
        }},
        {P,"f.dc",[](Context&) -> Va { return ok; }},
        {P,"b.new",[](Context&) -> Va { return ok; }},
        {P,"b.load",[](Context& x) { return bag(x,false); }},{P,"b.save",[](Context& x) { return bag(x,true); }},
    };
    return table;
}

} // namespace transmute::win64
