#include "win64/media/dib.hpp"
#include "win64/media/vfw.hpp"

#include <chrono>

// DrawDib of msvfw32: draws pictures, compressed ones included, on a DC.
namespace transmute::win64::media {
namespace {

struct Drawer {
    Va ic{};                  // for compressed pictures
    std::vector<Byte> input;  // the format it was opened for
    std::vector<Byte> output; // and what it makes of it
    std::vector<Byte> bits;   // the last picture, for DDF_UPDATE
    Va palette{};
    Dword count{}, draw_time{}, decompress_time{}, start_rate{};
};
struct Drawers : State {
    std::map<Va, Drawer> open;
    Va next{0x4444'0010};
};

constexpr Dword flag_update = 2, flag_dont_draw = 0x10, flag_not_key = 0x80;

Drawer* find(Context& x) {
    auto& open = x.core.state<Drawers>().open;
    const auto it = open.find(x.arg(0));
    return it == open.end() ? nullptr : &it->second;
}

void end(Context& x, Drawer& d) {
    if (const auto ic = std::exchange(d.ic, 0)) {
        vfw::send(x, ic, vfw::icm_decompress_end);
        vfw::close(x, ic);
    }
    std::vector<Byte>().swap(d.input);
    std::vector<Byte>().swap(d.output);
    std::vector<Byte>().swap(d.bits);
}

// Prepares for pictures in the format at `in`.
bool begin(Context& x, Drawer& d, Va in) {
    const auto dib = Dib::read(x.memory, in, false);
    if (dib.h.width <= 0 || dib.h.height == 0) return false;
    if (dib.h.compression == bi_rgb || dib.h.compression == bi_bitfields) {
        if (dib.h.height < 0 || !dib.plain()) return false;
        if (d.ic) end(x, d);
        return true;
    }
    const auto format = read_array<Byte>(x.memory, in, dib.header_bytes());
    // The size of a compressed picture differs from frame to frame.
    const auto same = [](const std::vector<Byte>& a, const std::vector<Byte>& b) {
        return a.size() == b.size() && !std::memcmp(a.data(), b.data(), 20) && !std::memcmp(a.data() + 24, b.data() + 24, a.size() - 24);
    };
    if (d.ic && same(d.input, format)) return true;
    end(x, d);
    const auto ic = vfw::locate(x, vfw::type_video, 0, in, 0, vfw::mode_decompress);
    if (!ic) return false;
    d.output = vfw::decompressed_format(x, ic, in);
    bool good = !d.output.empty();
    if (good) {
        Scratch out(x, d.output.size());
        x.memory.write(out, d.output.data(), d.output.size());
        good = !vfw::send(x, ic, vfw::icm_decompress_begin, in, out);
    }
    if (!good) {
        vfw::close(x, ic);
        return false;
    }
    d.ic = ic;
    d.input = format;
    return true;
}

Va DrawDibOpen(Context& x) {
    auto& s = x.core.state<Drawers>();
    s.open[s.next += 16];
    return s.next;
}
Va DrawDibClose(Context& x) {
    auto* d = find(x);
    if (!d) return 0;
    end(x, *d);
    x.core.state<Drawers>().open.erase(x.arg(0));
    return 1;
}
Va DrawDibBegin(Context& x) {
    auto* d = find(x);
    return d && x.arg(4) && begin(x, *d, x.arg(4));
}
Va DrawDibEnd(Context& x) {
    auto* d = find(x);
    if (d) end(x, *d);
    return d != nullptr;
}

Va DrawDibDraw(Context& x) {
    auto* d = find(x);
    const auto dc = x.arg(1), in = x.arg(6);
    const auto flags = x.u32(12);
    auto data = x.arg(7);
    if (!d || !in) return 0;
    Area to{x.i32(2), x.i32(3), x.i32(4), x.i32(5)}, from{x.i32(8), x.i32(9), x.i32(10), x.i32(11)};
    if (to.width == -1) to.width = from.width;
    if (to.height == -1) to.height = from.height;
    if (!begin(x, *d, in)) return 0;
    const auto began = now_ms();
    const auto dib = Dib::read(x.memory, in, false);
    std::size_t bytes = image_bytes(dib.h);
    if (d->ic) {
        const auto out_header = [&] { BitmapHeader h; std::memcpy(&h, d->output.data(), sizeof(h)); return h; }();
        bytes = image_bytes(out_header);
        Scratch out(x, d->output.size() + bytes);
        x.memory.write(out, d->output.data(), d->output.size());
        const auto bits = out + d->output.size();
        if (!(flags & flag_update)) {
            if (!data) data = in + dib.header_bytes();
            Dword mode = flags & flag_not_key ? 0x08000000 : 0;
            if (vfw::decompress(x, d->ic, mode, in, data, out, bits)) return 0;
            d->bits.resize(bytes);
            x.memory.read(bits, d->bits.data(), bytes);
        } else if (d->bits.size() == bytes) {
            x.memory.write(bits, d->bits.data(), bytes);
        } else {
            return 0;
        }
        d->decompress_time += now_ms() - began;
        if (flags & flag_dont_draw) return 1;
        const auto lines = Long(x.gdi("StretchDIBits", dc, to.x, to.y, to.width, to.height, from.x,
            Long(rows(out_header)) - from.y - from.height, from.width, from.height, bits, Va(out), 0, 0x00cc0020));
        ++d->count;
        d->draw_time += now_ms() - began;
        return lines != 0;
    }
    if (flags & flag_dont_draw) return 1;
    if (flags & flag_update && !data) return 0;
    if (!data) data = in + dib.header_bytes();
    // StretchDIBits counts source rows from the bottom of the picture.
    const auto lines = Long(x.gdi("StretchDIBits", dc, to.x, to.y, to.width, to.height, from.x,
        dib.h.height - from.y - from.height, from.width, from.height, data, in, 0, 0x00cc0020));
    ++d->count;
    d->draw_time += now_ms() - began;
    return lines != 0;
}

// Displays have no palette here, so there is nothing to select or change.
Va DrawDibRealize(Context& x) { find(x); return 0; }
Va DrawDibSetPalette(Context& x) {
    auto* d = find(x);
    if (d) d->palette = x.arg(1);
    return d != nullptr;
}
Va DrawDibGetPalette(Context& x) {
    const auto* d = find(x);
    if (!d) return 0;
    return d->palette ? d->palette : x.gdi("GetStockObject", 15); // DEFAULT_PALETTE
}
Va DrawDibChangePalette(Context& x) { return find(x) != nullptr; }
Va DrawDibGetBuffer(Context&) { return 0; } // pictures are not kept in guest memory
Va DrawDibStart(Context& x) {
    auto* d = find(x);
    if (d) d->start_rate = x.u32(1);
    return d != nullptr;
}
Va DrawDibStop(Context& x) { return find(x) != nullptr; }
Va DrawDibTime(Context& x) {
    auto* d = find(x);
    if (!d || !x.arg(1)) return 0;
    // DRAWDIBTIME: count, draw, decompress, dither, stretch, blt, setdibits
    x.memory.write(x.arg(1), std::array<Dword, 7>{d->count, d->draw_time, d->decompress_time, 0, 0, 0, 0});
    d->count = d->draw_time = d->decompress_time = 0;
    return 1;
}
Va DrawDibProfileDisplay(Context& x) {
    const auto header = x.arg(0) ? x.memory.read<BitmapHeader>(x.arg(0)) : BitmapHeader{};
    if (x.arg(0) && header.compression != bi_rgb) return 0;
    return 3; // PD_CAN_DRAW_DIB | PD_CAN_STRETCHDIB
}

Va StretchDIB(Context& x) {
    // (target, bits, x, y, width, height, source, bits, x, y, width, height)
    if (!x.arg(0) || !x.arg(6)) return 0;
    const auto target = Dib::read(x.memory, x.arg(0)), source = Dib::read(x.memory, x.arg(6));
    if (!target.plain() || !source.plain()) return 0;
    const auto picture = Picture::load(source, read_array<Byte>(x.memory, x.arg(7), image_bytes(source.h)));
    auto bits = read_array<Byte>(x.memory, x.arg(1), image_bytes(target.h));
    picture.store(target, bits, {x.i32(8), x.i32(9), x.i32(10), x.i32(11)}, {x.i32(2), x.i32(3), x.i32(4), x.i32(5)});
    x.memory.write(x.arg(1), bits.data(), bits.size());
    return 1;
}

template<Name const& Function> Va preview(Context& x) { return x.system("comdlg32.dll", Function, x.arg(0)); }
constexpr Name open_a = "GetOpenFileNameA", open_w = "GetOpenFileNameW", save_a = "GetSaveFileNameA", save_w = "GetSaveFileNameW";

} // namespace

#define DRAW(name) {"msvfw32.dll", #name, name}
std::span<const Export> drawdib_exports() {
    static constexpr Export exports[] = {
        DRAW(DrawDibBegin), DRAW(DrawDibChangePalette), DRAW(DrawDibClose), DRAW(DrawDibDraw), DRAW(DrawDibEnd),
        DRAW(DrawDibGetBuffer), DRAW(DrawDibGetPalette), DRAW(DrawDibOpen), DRAW(DrawDibProfileDisplay), DRAW(DrawDibRealize),
        DRAW(DrawDibSetPalette), DRAW(DrawDibStart), DRAW(DrawDibStop), DRAW(DrawDibTime), DRAW(StretchDIB),
        {"msvfw32.dll", "GetOpenFileNamePreview", preview<open_a>}, {"msvfw32.dll", "GetOpenFileNamePreviewA", preview<open_a>},
        {"msvfw32.dll", "GetOpenFileNamePreviewW", preview<open_w>}, {"msvfw32.dll", "GetSaveFileNamePreviewA", preview<save_a>},
        {"msvfw32.dll", "GetSaveFileNamePreviewW", preview<save_w>},
    };
    return exports;
}

} // namespace transmute::win64::media
