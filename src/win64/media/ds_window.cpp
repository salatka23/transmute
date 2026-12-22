#include "win64/media/ds_window.hpp"
#include "win64/media/player.hpp"
#include "win64/media/raster.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>

namespace transmute::win64::media::ds {

// ---- Pictures ----------------------------------------------------------

std::optional<PictureReader> PictureReader::open(const Format& format) {
    const auto v = VideoFormat::parse(format);
    if (format.major != major_video || !v || !sane(v->bitmap)) return {};
    PictureReader r;
    r.bitmap.h = v->bitmap;
    if (!v->bitmap.bits) // the subtype says it too
        for (const auto& [sub, bits] : {std::pair{rgb8, Word(8)}, {rgb565, Word(16)}, {rgb555, Word(16)}, {rgb24, Word(24)}, {rgb32, Word(32)}})
            if (format.sub == sub) r.bitmap.h.bits = bits;
    if (v->bitmap.compression == bi_rgb || v->bitmap.compression == bi_bitfields) {
        const auto words = std::min<std::size_t>(v->tail.size() / 4, 256);
        std::vector<Dword> table(words);
        std::memcpy(table.data(), v->tail.data(), 4 * words);
        if (v->bitmap.compression == bi_bitfields) {
            if (words < 3) return {};
            r.bitmap.masks = {table[0], table[1], table[2]};
        } else if (r.bitmap.h.bits <= 8) {
            for (auto& c : table) c &= 0xffffff;
            table.resize(256);
            r.bitmap.colors = std::move(table);
        } else if (r.bitmap.h.bits == 16 && format.sub == rgb565) {
            r.bitmap.h.compression = bi_bitfields;
            r.bitmap.masks = {0xf800, 0x07e0, 0x001f};
        }
        if (!r.bitmap.plain()) return {};
        return r;
    }
    r.sub = media_guid(v->bitmap.compression);
    if (!convertible(r.sub)) return {};
    return r;
}

Picture PictureReader::read(std::span<const Byte> bits) const {
    const auto& h = bitmap.h;
    const auto height = Dword(rows(h));
    if (sub == null_guid) {
        if (bits.size() < image_bytes(h)) return {};
        return Picture::load(bitmap, bits);
    }
    const bool packed = h.bits == 16 || h.bits == 32 || h.bits == 24;
    const Plane from{sub, Dword(h.width), height, packed ? std::ptrdiff_t(row_bytes(h.width, h.bits)) : std::ptrdiff_t(h.width), 0};
    const Plane to{mf::video_rgb32, Dword(h.width), height, std::ptrdiff_t(h.width) * 4, 0};
    Picture p(h.width, Long(height));
    const Box whole{0, 0, Dword(h.width), height};
    const auto out = std::span(reinterpret_cast<Byte*>(p.pixels.data()), 4 * p.pixels.size());
    return convert_picture(from, whole, {}, bits, to, whole, {}, out) ? p : Picture();
}

// ---- The window --------------------------------------------------------

namespace {

enum : Dword {
    style_visible = 0x10000000, style_child = 0x40000000, style_popup = 0x80000000, style_disabled = 0x08000000, style_minimize = 0x20000000,
    style_maximize = 0x01000000, style_hscroll = 0x00100000, style_vscroll = 0x00200000, style_overlapped_window = 0x00cf0000, style_clip_siblings = 0x04000000,
    style_clip_children = 0x02000000, ex_no_parent_notify = 4,
};
enum : Dword { pos_no_size = 1, pos_no_move = 2, pos_no_order = 4, pos_no_activate = 0x10, pos_frame_changed = 0x20 };
enum : int { index_style = -16, index_ex_style = -20 };
constexpr Dword destroy_message = 0x7f31;

struct VideoWindows : media::State {
    struct Entry { std::weak_ptr<Object> object; VideoWindow* window; };
    std::map<Va, Entry> all;
    bool registered{};
};

Va procedure(Context& x) {
    const auto window = x.arg(0);
    const auto message = x.u32(1);
    auto& all = x.core.state<VideoWindows>().all;
    if (message == destroy_message) return x.user("DestroyWindow", window);
    const auto it = all.find(window);
    if (const auto keep = it == all.end() ? nullptr : it->second.object.lock()) {
        auto& w = *it->second.window;
        if (message == 0x0082) w.window = 0, all.erase(it); // WM_NCDESTROY
        else return w.message(x);
    }
    return x.user("DefWindowProcW", window, message, x.arg(2), x.arg(3));
}

constexpr Export exports[] = {{"media", "VideoWindow", procedure}};

} // namespace

std::span<const Export> ds_window_exports() { return exports; }

void VideoWindow::create_window(Context& x, const std::shared_ptr<Object>& self) {
    constexpr std::u16string_view name = u"VideoRenderer", title = u"ActiveMovie Window";
    const Scratch c(x, 72 + 128);
    x.memory.write(c + 72, name.data(), 2 * name.size() + 2);
    x.memory.write(c + 136, title.data(), 2 * title.size() + 2);
    auto& windows = x.core.state<VideoWindows>();
    const auto module = x.kernel("GetModuleHandleW", 0);
    if (!windows.registered) {
        x.memory.write<Dword>(c, 8); // CS_DBLCLKS
        x.memory.write<Va>(c + 8, x.core.service("media", "VideoWindow"));
        x.memory.write<Va>(c + 24, module);
        x.memory.write<Va>(c + 40, x.user("LoadCursorW", 0, 32512));
        x.memory.write<Va>(c + 64, c + 72);
        windows.registered = Word(x.user("RegisterClassW", c)) != 0;
    }
    constexpr Dword at = 0x80000000; // CW_USEDEFAULT
    window = x.user("CreateWindowExW", 0, c + 72, c + 136, style_overlapped_window | style_clip_siblings | style_clip_children, at, at, at, at, 0, 0, module, 0);
    if (window) windows.all[window] = {self, this};
}

void VideoWindow::destroy_window(Context& x) {
    const auto w = std::exchange(window, 0);
    if (!w) return;
    x.core.state<VideoWindows>().all.erase(w);
    if (Dword(x.user("GetWindowThreadProcessId", w, 0)) != Dword(x.kernel("GetCurrentThreadId"))) {
        x.user("PostMessageW", w, destroy_message, 0, 0);
        return;
    }
    // The parent is not to hear of it.
    if (owner) x.user("SetWindowLongW", w, Va(std::int64_t(index_ex_style)), Dword(x.user("GetWindowLongW", w, Va(std::int64_t(index_ex_style)))) | ex_no_parent_notify);
    x.user("DestroyWindow", w);
}

Long VideoWindow::style(Context& x, int index) const { return Long(x.user("GetWindowLongW", window, Va(std::int64_t(index)))); }
bool VideoWindow::visible(Context& x) const { return Dword(x.user("IsWindowVisible", window)); }

void VideoWindow::connected_as(Context& x, const Format& format) {
    const auto before = std::pair{video_width(), video_height()};
    video = VideoFormat::parse(format);
    if (!video || before == std::pair{video_width(), video_height()}) return;
    source = {0, 0, video_width(), video_height()};
    target.reset();
    if (!window || owner) return;
    const Scratch r(x, 16);
    x.memory.write(r, Rect{0, 0, video_width(), video_height()});
    x.user("AdjustWindowRectEx", r, style(x, index_style), 0, style(x, index_ex_style));
    const auto to = x.memory.read<Rect>(r);
    x.user("SetWindowPos", window, 0, 0, 0, to.right - to.left, to.bottom - to.top, pos_no_move | pos_no_order | pos_no_activate);
}

void VideoWindow::show(Context& x) {
    if (auto_show && window && !visible(x)) x.user("ShowWindow", window, owner ? 8 : 5); // SW_SHOWNA, SW_SHOW
}

Area VideoWindow::client(Context& x) const {
    const Scratch r(x, 16);
    x.memory.write(r, Rect{});
    x.user("GetClientRect", window, r);
    const auto c = x.memory.read<Rect>(r);
    return {0, 0, c.right, c.bottom};
}

void VideoWindow::draw(Context& x) {
    if (!window || !visible(x)) return;
    const auto dc = x.user("GetDC", window);
    if (!dc) return;
    draw(x, dc);
    x.user("ReleaseDC", window, dc);
}
void VideoWindow::draw(Context& x, Va dc, Area whole, Area to) {
    to = fitted(to);
    const auto* p = picture();
    const bool filled = p && p->width && to.width > 0 && to.height > 0;
    const auto brush = x.gdi("CreateSolidBrush", border);
    const Scratch s(x, 16);
    const auto fill = [&](Long left, Long top, Long right, Long bottom) {
        if (left >= right || top >= bottom) return;
        x.memory.write(s, Rect{left, top, right, bottom});
        x.user("FillRect", dc, s, brush);
    };
    if (filled) {
        const auto right = to.x + to.width, bottom = to.y + to.height;
        const auto top = std::max(to.y, whole.y), end = std::min(bottom, whole.y + whole.height);
        fill(whole.x, whole.y, whole.x + whole.width, to.y);
        fill(whole.x, bottom, whole.x + whole.width, whole.y + whole.height);
        fill(whole.x, top, to.x, end);
        fill(right, top, whole.x + whole.width, end);
    } else {
        fill(whole.x, whole.y, whole.x + whole.width, whole.y + whole.height);
    }
    x.gdi("DeleteObject", brush);
    p = picture(); // it may have changed
    if (filled && p && p->width) paint(x, dc, *p, source, to);
}

Va VideoWindow::message(Context& x) {
    const auto w = x.arg(0);
    const auto m = x.u32(1);
    const auto standard = [&] { return x.user("DefWindowProcW", w, m, x.arg(2), x.arg(3)); };
    const bool input = m == 0x21 || (m >= 0xa1 && m <= 0xa9) || m == 0x100 || m == 0x101 || (m >= 0x200 && m <= 0x209);
    if (drain && input) {
        x.user("PostMessageW", drain, m, x.arg(2), x.arg(3));
        return 0;
    }
    switch (m) {
    case 0x0f: { // WM_PAINT
        const Scratch p(x, 80);
        const auto dc = x.user("BeginPaint", w, p);
        if (dc) draw(x, dc);
        x.user("EndPaint", w, p);
        return 0;
    }
    case 0x14: return 1; // WM_ERASEBKGND
    case 0x05: // WM_SIZE
        x.user("InvalidateRect", w, 0, 0);
        return standard();
    case 0x10: // WM_CLOSE
        x.user("ShowWindow", w, 0);
        user_closed(x);
        return 0;
    case 0x20: // WM_SETCURSOR
        if (!cursor_hidden || Word(x.u32(3)) != 1) return standard();
        x.user("SetCursor", 0);
        return 1;
    default: return standard();
    }
}

// ---- IVideoWindow ------------------------------------------------------

template<class T> Va VideoWindow::get(Context& x, const T& value) {
    if (!x.arg(1)) return e_pointer;
    if (const auto hr = usable()) return hr;
    x.put(1, value);
    return s_ok;
}
template<class F> Va VideoWindow::get_with(Context& x, F&& value) {
    if (!x.arg(1)) return e_pointer;
    if (const auto hr = usable()) return hr;
    x.put(1, value());
    return s_ok;
}
#define USABLE() if (const auto usable_ = usable()) return usable_

Va VideoWindow::SetCaption(Context& x) {
    USABLE();
    x.user("SetWindowTextW", window, x.arg(1));
    return s_ok;
}
Va VideoWindow::Caption(Context& x) {
    if (x.arg(1)) x.put(1, Va{});
    return get_with(x, [&] {
        const auto n = Dword(x.user("GetWindowTextLengthW", window));
        const Scratch s(x, 2 * n + 2);
        x.memory.write(s, char16_t{});
        x.user("GetWindowTextW", window, s, n + 1);
        return x.system("oleaut32.dll", "SysAllocString", s);
    });
}
Va VideoWindow::restyle(Context& x, int index, Dword value) {
    x.user("SetWindowLongW", window, Va(std::int64_t(index)), value);
    x.user("SetWindowPos", window, 0, 0, 0, 0, 0, pos_no_size | pos_no_move | pos_no_order | pos_no_activate | pos_frame_changed);
    return s_ok;
}
Va VideoWindow::SetWindowStyle(Context& x) {
    USABLE();
    const auto wanted = x.u32(1);
    if (wanted & (style_disabled | style_hscroll | style_vscroll | style_maximize | style_minimize)) return e_invalid_arg;
    // Whether it is shown and how large is not for the style to say.
    const auto kept = Dword(style(x, index_style)) & (style_minimize | style_maximize);
    return restyle(x, index_style, (wanted & ~style_visible) | kept | (visible(x) ? style_visible : 0));
}
Va VideoWindow::WindowStyle(Context& x) { return get_with(x, [&] { return style(x, index_style); }); }
Va VideoWindow::SetWindowStyleEx(Context& x) {
    USABLE();
    return restyle(x, index_ex_style, x.u32(1));
}
Va VideoWindow::WindowStyleEx(Context& x) { return get_with(x, [&] { return style(x, index_ex_style); }); }
Va VideoWindow::SetAutoShow(Context& x) {
    USABLE();
    auto_show = x.i32(1) ? -1 : 0;
    return s_ok;
}
Va VideoWindow::AutoShow(Context& x) { return get(x, auto_show); }
Va VideoWindow::SetWindowState(Context& x) {
    USABLE();
    x.user("ShowWindow", window, x.u32(1));
    return s_ok;
}
Va VideoWindow::WindowState(Context& x) {
    return get_with(x, [&]() -> Long {
        if (!visible(x)) return 0;                           // SW_HIDE
        if (Dword(x.user("IsIconic", window))) return 6;     // SW_MINIMIZE
        return Dword(x.user("IsZoomed", window)) ? 3 : 5;    // SW_MAXIMIZE, SW_SHOW
    });
}
Va VideoWindow::SetBackgroundPalette(Context&) {
    USABLE();
    return s_ok; // displays have no palette to share
}
Va VideoWindow::BackgroundPalette(Context& x) { return get(x, Long{}); }
Va VideoWindow::SetVisible(Context& x) {
    USABLE();
    x.user("ShowWindow", window, x.i32(1) ? 5 : 0);
    return s_ok;
}
Va VideoWindow::Visible(Context& x) { return get_with(x, [&] { return Long(visible(x) ? -1 : 0); }); }

Area VideoWindow::position(Context& x) const {
    const Scratch r(x, 16);
    x.memory.write(r, Rect{});
    x.user("GetWindowRect", window, r);
    if (owner) x.user("MapWindowPoints", 0, owner, r, 2);
    const auto p = x.memory.read<Rect>(r);
    return {p.left, p.top, p.right - p.left, p.bottom - p.top};
}
Va VideoWindow::move(Context& x, const Area& to, Dword flags) {
    x.user("SetWindowPos", window, 0, to.x, to.y, to.width, to.height, flags | pos_no_order | pos_no_activate);
    return s_ok;
}
Va VideoWindow::SetLeft(Context& x) {
    USABLE();
    auto p = position(x);
    p.x = x.i32(1);
    return move(x, p, pos_no_size);
}
Va VideoWindow::SetTop(Context& x) {
    USABLE();
    auto p = position(x);
    p.y = x.i32(1);
    return move(x, p, pos_no_size);
}
Va VideoWindow::SetWidth(Context& x) {
    USABLE();
    auto p = position(x);
    p.width = x.i32(1);
    return move(x, p, pos_no_move);
}
Va VideoWindow::SetHeight(Context& x) {
    USABLE();
    auto p = position(x);
    p.height = x.i32(1);
    return move(x, p, pos_no_move);
}
Va VideoWindow::Left(Context& x) { return get_with(x, [&] { return position(x).x; }); }
Va VideoWindow::Top(Context& x) { return get_with(x, [&] { return position(x).y; }); }
Va VideoWindow::Width(Context& x) { return get_with(x, [&] { return position(x).width; }); }
Va VideoWindow::Height(Context& x) { return get_with(x, [&] { return position(x).height; }); }
Va VideoWindow::SetWindowPosition(Context& x) {
    USABLE();
    return move(x, {x.i32(1), x.i32(2), x.i32(3), x.i32(4)});
}
Va VideoWindow::GetWindowPosition(Context& x) {
    if (!x.arg(1) || !x.arg(2) || !x.arg(3) || !x.arg(4)) return e_pointer;
    USABLE();
    const auto p = position(x);
    x.put(1, p.x), x.put(2, p.y), x.put(3, p.width), x.put(4, p.height);
    return s_ok;
}

Va VideoWindow::SetOwner(Context& x) {
    USABLE();
    const auto next = x.arg(1);
    if (next == owner) return s_ok;
    const auto now = Dword(style(x, index_style));
    owner = next;
    if (next) {
        x.user("SetWindowLongW", window, Va(std::int64_t(index_style)), (now & ~style_popup) | style_child);
        x.user("SetParent", window, next);
    } else {
        x.user("SetParent", window, 0);
        x.user("SetWindowLongW", window, Va(std::int64_t(index_style)), now & ~style_child);
    }
    x.user("SetWindowPos", window, 0, 0, 0, 0, 0, pos_no_size | pos_no_move | pos_no_order | pos_no_activate | pos_frame_changed);
    return s_ok;
}
Va VideoWindow::Owner(Context& x) { return get(x, owner); }
Va VideoWindow::SetMessageDrain(Context& x) {
    USABLE();
    drain = x.arg(1);
    return s_ok;
}
Va VideoWindow::MessageDrain(Context& x) { return get(x, drain); }
Va VideoWindow::BorderColor(Context& x) { return get(x, border); }
Va VideoWindow::SetBorderColor(Context& x) {
    USABLE();
    border = x.u32(1);
    if (window) x.user("InvalidateRect", window, 0, 0);
    return s_ok;
}
// The graph does this for renderers that cannot.
Va VideoWindow::FullScreenMode(Context& x) { return x.arg(1) ? e_not_impl : e_pointer; }
Va VideoWindow::SetFullScreenMode(Context&) { return e_not_impl; }
Va VideoWindow::SetWindowForeground(Context& x) {
    USABLE();
    if (x.i32(1) != 0 && x.i32(1) != -1) return e_invalid_arg;
    const bool active = x.i32(1);
    x.user("SetWindowPos", window, 0, 0, 0, 0, 0, pos_no_size | pos_no_move | 0x40 | (active ? 0 : pos_no_activate)); // SWP_SHOWWINDOW
    if (active) x.user("SetForegroundWindow", window);
    return s_ok;
}
Va VideoWindow::NotifyOwnerMessage(Context& x) {
    USABLE();
    constexpr Dword passed[] = {0x15, 0x1b, 0x1c, 0x7e, 0x30f, 0x310, 0x311}; // colors, devices, activation, display and palettes
    if (std::ranges::find(passed, x.u32(2)) != std::end(passed)) x.user("SendMessageW", window, x.u32(2), x.arg(3), x.arg(4));
    return s_ok;
}
Va VideoWindow::ideal(Context& x, bool greatest) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    USABLE();
    Long width{}, height{};
    if (const auto hr = ideal_size(x, greatest, width, height); failed(hr)) return hr;
    x.put(1, width), x.put(2, height);
    return s_ok;
}
Va VideoWindow::GetMinIdealImageSize(Context& x) { return ideal(x, false); }
Va VideoWindow::GetMaxIdealImageSize(Context& x) { return ideal(x, true); }
Va VideoWindow::GetRestorePosition(Context& x) {
    if (!x.arg(1) || !x.arg(2) || !x.arg(3) || !x.arg(4)) return e_pointer;
    USABLE();
    const Scratch p(x, 44); // WINDOWPLACEMENT
    x.memory.write<Dword>(p, 44);
    x.user("GetWindowPlacement", window, p);
    const auto r = x.memory.read<Rect>(p + 28);
    x.put(1, r.left), x.put(2, r.top), x.put(3, r.right - r.left), x.put(4, r.bottom - r.top);
    return s_ok;
}
Va VideoWindow::HideCursor(Context& x) {
    USABLE();
    if (x.i32(1) != 0 && x.i32(1) != -1) return e_invalid_arg;
    cursor_hidden = x.i32(1);
    return s_ok;
}
Va VideoWindow::IsCursorHidden(Context& x) { return get(x, Long(cursor_hidden ? -1 : 0)); }

// ---- IBasicVideo -------------------------------------------------------

Va VideoWindow::AvgTimePerFrame(Context& x) { return get_with(x, [&] { return double(video->frame_time) / double(second); }); }
Va VideoWindow::BitRate(Context& x) { return get_with(x, [&] { return video->bit_rate; }); }
Va VideoWindow::BitErrorRate(Context& x) { return get_with(x, [&] { return video->error_rate; }); }
Va VideoWindow::VideoWidth(Context& x) { return get(x, video_width()); }
Va VideoWindow::VideoHeight(Context& x) { return get(x, video_height()); }

Va VideoWindow::set_source(Context& x, const Area& to) {
    if (to.x < 0 || to.y < 0 || to.width <= 0 || to.height <= 0 || to.width > video_width() - to.x || to.height > video_height() - to.y) return e_invalid_arg;
    source = to;
    if (window) x.user("InvalidateRect", window, 0, 0);
    return s_ok;
}
Va VideoWindow::set_target(Context& x, const Area& to) {
    if (to.width <= 0 || to.height <= 0) return e_invalid_arg;
    target = to;
    if (window) x.user("InvalidateRect", window, 0, 0);
    return s_ok;
}
#define CHANGE(setter, area, field) \
    USABLE(); \
    auto to = area; \
    to.field = x.i32(1); \
    return setter(x, to)
Va VideoWindow::SetSourceLeft(Context& x) { CHANGE(set_source, source, x); }
Va VideoWindow::SetSourceTop(Context& x) { CHANGE(set_source, source, y); }
Va VideoWindow::SetSourceWidth(Context& x) { CHANGE(set_source, source, width); }
Va VideoWindow::SetSourceHeight(Context& x) { CHANGE(set_source, source, height); }
Va VideoWindow::SetDestinationLeft(Context& x) { CHANGE(set_target, area(x), x); }
Va VideoWindow::SetDestinationTop(Context& x) { CHANGE(set_target, area(x), y); }
Va VideoWindow::SetDestinationWidth(Context& x) { CHANGE(set_target, area(x), width); }
Va VideoWindow::SetDestinationHeight(Context& x) { CHANGE(set_target, area(x), height); }
#undef CHANGE
Va VideoWindow::SourceLeft(Context& x) { return get(x, source.x); }
Va VideoWindow::SourceTop(Context& x) { return get(x, source.y); }
Va VideoWindow::SourceWidth(Context& x) { return get(x, source.width); }
Va VideoWindow::SourceHeight(Context& x) { return get(x, source.height); }
Va VideoWindow::DestinationLeft(Context& x) { return get_with(x, [&] { return area(x).x; }); }
Va VideoWindow::DestinationTop(Context& x) { return get_with(x, [&] { return area(x).y; }); }
Va VideoWindow::DestinationWidth(Context& x) { return get_with(x, [&] { return area(x).width; }); }
Va VideoWindow::DestinationHeight(Context& x) { return get_with(x, [&] { return area(x).height; }); }
Va VideoWindow::SetSourcePosition(Context& x) {
    USABLE();
    return set_source(x, {x.i32(1), x.i32(2), x.i32(3), x.i32(4)});
}
Va VideoWindow::SetDestinationPosition(Context& x) {
    USABLE();
    return set_target(x, {x.i32(1), x.i32(2), x.i32(3), x.i32(4)});
}
namespace {
Va put_area(Context& x, const Area& a) {
    x.put(1, a.x), x.put(2, a.y), x.put(3, a.width), x.put(4, a.height);
    return s_ok;
}
bool lacks_pointer(Context& x) { return !x.arg(1) || !x.arg(2) || !x.arg(3) || !x.arg(4); }
} // namespace
Va VideoWindow::GetSourcePosition(Context& x) {
    if (lacks_pointer(x)) return e_pointer;
    USABLE();
    return put_area(x, source);
}
Va VideoWindow::GetDestinationPosition(Context& x) {
    if (lacks_pointer(x)) return e_pointer;
    USABLE();
    return put_area(x, area(x));
}
Va VideoWindow::SetDefaultSourcePosition(Context& x) {
    USABLE();
    return set_source(x, {0, 0, video_width(), video_height()});
}
Va VideoWindow::SetDefaultDestinationPosition(Context& x) {
    USABLE();
    target.reset();
    if (window) x.user("InvalidateRect", window, 0, 0);
    return s_ok;
}
Va VideoWindow::GetVideoSize(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    USABLE();
    x.put(1, video_width()), x.put(2, video_height());
    return s_ok;
}
Va VideoWindow::GetVideoPaletteEntries(Context& x) {
    if (!x.arg(3)) return e_pointer;
    USABLE();
    x.put(3, 0u);
    return vfw_error(0x220); // VFW_E_NO_PALETTE_AVAILABLE
}
Va VideoWindow::GetCurrentImage(Context& x) {
    if (!x.arg(1)) return e_pointer;
    USABLE();
    return current_image(x, x.arg(1), x.arg(2));
}
Va VideoWindow::IsUsingDefaultSource(Context&) {
    USABLE();
    return source.x || source.y || source.width != video_width() || source.height != video_height() ? s_false : s_ok;
}
Va VideoWindow::IsUsingDefaultDestination(Context&) {
    USABLE();
    return target ? s_false : s_ok;
}
Va VideoWindow::GetPreferredAspectRatio(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    USABLE();
    auto a = video->aspect.value_or(std::pair{Dword(video_width()), Dword(video_height())});
    if (const auto d = std::gcd(a.first, a.second)) a.first /= d, a.second /= d;
    x.put(1, a.first), x.put(2, a.second);
    return s_ok;
}

namespace {
#define PUT(name) {"put_" #name, bound<VideoWindow, &VideoWindow::Set##name>}
#define GET(name) {"get_" #name, bound<VideoWindow, &VideoWindow::name>}
constexpr Method window_methods[] = {
    PUT(Caption), GET(Caption), PUT(WindowStyle), GET(WindowStyle), PUT(WindowStyleEx), GET(WindowStyleEx), PUT(AutoShow), GET(AutoShow), PUT(WindowState),
    GET(WindowState), PUT(BackgroundPalette), GET(BackgroundPalette), PUT(Visible), GET(Visible), PUT(Left), GET(Left), PUT(Width), GET(Width), PUT(Top), GET(Top),
    PUT(Height), GET(Height), PUT(Owner), GET(Owner), PUT(MessageDrain), GET(MessageDrain), GET(BorderColor), PUT(BorderColor), GET(FullScreenMode),
    PUT(FullScreenMode), MEDIA_METHOD(VideoWindow, SetWindowForeground), MEDIA_METHOD(VideoWindow, NotifyOwnerMessage), MEDIA_METHOD(VideoWindow, SetWindowPosition),
    MEDIA_METHOD(VideoWindow, GetWindowPosition), MEDIA_METHOD(VideoWindow, GetMinIdealImageSize),
    MEDIA_METHOD(VideoWindow, GetMaxIdealImageSize), MEDIA_METHOD(VideoWindow, GetRestorePosition), MEDIA_METHOD(VideoWindow, HideCursor),
    MEDIA_METHOD(VideoWindow, IsCursorHidden)};
constexpr Method basic_video_methods[] = {
    GET(AvgTimePerFrame), GET(BitRate), GET(BitErrorRate), GET(VideoWidth), GET(VideoHeight), PUT(SourceLeft), GET(SourceLeft), PUT(SourceWidth), GET(SourceWidth),
    PUT(SourceTop), GET(SourceTop), PUT(SourceHeight), GET(SourceHeight), PUT(DestinationLeft), GET(DestinationLeft), PUT(DestinationWidth), GET(DestinationWidth),
    PUT(DestinationTop), GET(DestinationTop), PUT(DestinationHeight), GET(DestinationHeight), MEDIA_METHOD(VideoWindow, SetSourcePosition),
    MEDIA_METHOD(VideoWindow, GetSourcePosition), MEDIA_METHOD(VideoWindow, SetDefaultSourcePosition), MEDIA_METHOD(VideoWindow, SetDestinationPosition),
    MEDIA_METHOD(VideoWindow, GetDestinationPosition), MEDIA_METHOD(VideoWindow, SetDefaultDestinationPosition), MEDIA_METHOD(VideoWindow, GetVideoSize),
    MEDIA_METHOD(VideoWindow, GetVideoPaletteEntries), MEDIA_METHOD(VideoWindow, GetCurrentImage), MEDIA_METHOD(VideoWindow, IsUsingDefaultSource),
    MEDIA_METHOD(VideoWindow, IsUsingDefaultDestination)};
constexpr Method aspect_methods[] = {MEDIA_METHOD(VideoWindow, GetPreferredAspectRatio)};
#undef PUT
#undef GET
} // namespace

constexpr Interface video_window_type{"RendererVideoWindow", iid_video_window, &dispatch_type, window_methods};
constexpr Interface basic_video_type{"RendererBasicVideo", iid_basic_video, &dispatch_type, basic_video_methods};
constexpr Interface basic_video2_type{"RendererBasicVideo2", guid(0x329bb360, 0xf6ea, 0x11d1, {0x90, 0x38, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x98}), &basic_video_type, aspect_methods};

} // namespace transmute::win64::media::ds
