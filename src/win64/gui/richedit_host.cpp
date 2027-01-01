// Windowless RichEdit: CreateTextServices, ITextServices and the calls it
// makes on the application's ITextHost. Written from textserv.h as Microsoft
// Learn documents it:
// https://learn.microsoft.com/windows/win32/controls/windowless-rich-edit-controls
// https://learn.microsoft.com/windows/win32/api/textserv/

#include "win64/gui/richedit_objects.hpp"

namespace transmute::win64::richedit {
namespace {

// ITextHost vtable slots.
enum : unsigned {
    host_get_dc = 3, host_release_dc = 4, host_show_scrollbar = 5, host_enable_scrollbar = 6, host_scroll_range = 7,
    host_scroll_pos = 8, host_invalidate = 9, host_view_change = 10, host_create_caret = 11, host_show_caret = 12,
    host_caret_pos = 13, host_scroll_window = 16, host_set_capture = 17, host_set_focus = 18, host_set_cursor = 19,
    host_client_rect = 24, host_view_inset = 25, host_char_format = 26, host_para_format = 27, host_sys_color = 28,
    host_back_style = 29, host_max_length = 30, host_scrollbars = 31, host_password = 32, host_property_bits = 37,
    host_notify = 38,
};

// TXTBIT_* properties.
enum : Word {
    bit_rich = 1, bit_multiline = 2, bit_readonly = 4, bit_password = 0x10, bit_hide_selection = 0x20,
    bit_word_wrap = 0x400, bit_inset = 0x2000, bit_back_style = 0x4000, bit_max_length = 0x8000,
    bit_scrollbar = 0x10000, bit_char_format = 0x20000, bit_para_format = 0x40000, bit_client_rect = 0x100000,
    bit_all = 0x3fffff,
};

constexpr Word disable_no_scroll = 0x2000;

} // namespace

void Services::Impl::visit_windowless(Call& c, const std::shared_ptr<Windowless>& window, Text& text,
                                      const Control::Visitor& visitor, offscreen::Surface* canvas,
                                      std::optional<Rect> area) {
    auto& m = c.memory;
    const Va host_object = window->host;
    std::vector<std::unique_ptr<Block>> pages;
    auto scratch = [&](Va bytes) { return pages.emplace_back(std::make_unique<Block>(*this, c, bytes))->address; };
    if (!window->scratch) window->scratch = std::make_unique<offscreen::Surface>(1, 1, nullptr, 0, 0, true);
    if (!area && window->active) {
        const Va rect = scratch(16);
        if (!Word(self.method(c, host_object, host_client_rect, {rect}))) {
            const auto r = m.read<std::array<std::int32_t, 4>>(rect);
            window->area = {r[0], r[1], r[2], r[3]};
        }
    }
    Host host{c, 0, 0, window->style, canvas ? *canvas : *window->scratch, area.value_or(window->area),
              window->ui_active, {}, {}, {}, {}, {}, {}, {}};
    host.scratch = scratch;
    host.font = hooks.font;
    host.pressed = hooks.pressed;
    host.services = &self;
    host.focus = [&] { self.method(c, host_object, host_set_focus); };
    host.capture = [&](bool on) { self.method(c, host_object, host_set_capture, {on}); };
    host.text_notify = [&](Word code, Va data) { return Va(Word(self.method(c, host_object, host_notify, {code, data}))); };
    host.view_changed = [&] { self.method(c, host_object, host_view_change, {window->active}); };
    host.scrolled = [&](int dx, int dy) {
        if (window->active) self.method(c, host_object, host_scroll_window, {Va(dx), Va(dy), 0, 0, 0, 0, 2}); // SW_INVALIDATE
    };
    host.scrollbar = [&](int bar, int low, int high, unsigned page, int position) {
        if (!window->active) return;
        const Va enabled = high - low >= int(page);
        self.method(c, host_object, host_scroll_range, {Va(bar), Va(low), Va(enabled ? high : low), 0});
        self.method(c, host_object, host_scroll_pos, {Va(bar), Va(position), 1});
        if (window->style & disable_no_scroll) self.method(c, host_object, host_enable_scrollbar, {Va(bar), Va(enabled ? 0 : 3)});
        else self.method(c, host_object, host_show_scrollbar, {Va(bar), enabled});
    };
    const auto caret = text.position();
    visitor(host);
    if (text.detached || canvas || !window->active) return;
    if (text.needs_paint && !text.frozen) self.method(c, host_object, host_invalidate, {0, 0});
    if (window->ui_active && !text.detached && (caret != text.position() || !text.caret_shown)) {
        // The host owns the caret of a windowless control.
        const auto [x, y] = text.point_of(host, text.position());
        const auto& line = text.lines[text.line_of(text.position())];
        text.caret_shown = true;
        self.method(c, host_object, host_create_caret, {0, 1, Va(line.height)});
        self.method(c, host_object, host_caret_pos, {Va(x), Va(y)});
        self.method(c, host_object, host_show_caret, {1});
    }
}

// Reads the properties named by `mask` from the host.
void Services::Impl::host_properties(Call& c, Windowless& window, Text& text, Word mask, Word bits) {
    auto& m = c.memory;
    Block page(*this, c, 32);
    auto flag = [&](Word bit, Word style, bool set) {
        if (mask & bit) window.style = set ? window.style | style : window.style & ~style;
    };
    flag(bit_multiline, es_multiline, bits & bit_multiline);
    flag(bit_readonly, es_readonly, bits & bit_readonly);
    if (mask & bit_hide_selection) text.hide_selection = bits & bit_hide_selection;
    if (mask & bit_word_wrap) text.wrap = bits & bit_word_wrap;
    if (mask & bit_rich) text.text_mode = (text.text_mode & ~3u) | (bits & bit_rich ? 2 : 1);
    if (mask & bit_password) {
        text.password = 0;
        m.write<Word>(page.address, 0);
        if ((bits & bit_password) && !Word(self.method(c, window.host, host_password, {page.address})))
            text.password = m.read<char16_t>(page.address);
    }
    if (mask & bit_scrollbar) {
        m.write<Word>(page.address, 0);
        if (!Word(self.method(c, window.host, host_scrollbars, {page.address}))) {
            constexpr Word bars = ws_hscroll | ws_vscroll | es_autovscroll | es_autohscroll | disable_no_scroll;
            window.style = (window.style & ~bars) | (m.read<Word>(page.address) & bars);
        }
    }
    if (mask & bit_max_length) {
        m.write<Word>(page.address, 0);
        if (!Word(self.method(c, window.host, host_max_length, {page.address})))
            text.limit = m.read<Word>(page.address);
    }
    if (mask & bit_back_style) {
        m.write<Word>(page.address, 1);
        self.method(c, window.host, host_back_style, {page.address});
        text.transparent = m.read<Word>(page.address) == 0;
        if (text.system_background) text.background = Word(self.method(c, window.host, host_sys_color, {5})) & 0xffffff;
    }
    if (mask & bit_inset) {
        m.write(page.address, std::array<std::int32_t, 4>{});
        text.margin_left = text.margin_right = text.margin_top = 0;
        if (!Word(self.method(c, window.host, host_view_inset, {page.address}))) {
            const auto inset = m.read<std::array<std::int32_t, 4>>(page.address);
            text.margin_left = Text::pixels(inset[0]);
            text.margin_top = Text::pixels(inset[1]);
            text.margin_right = Text::pixels(inset[2]);
        }
    }
    text.style = window.style;
    if (mask & bit_char_format) {
        m.write<Va>(page.address, 0);
        if (!Word(self.method(c, window.host, host_char_format, {page.address})))
            if (const Va format = m.read<Va>(page.address))
                if (const auto f = text.read_char(c, format, text.default_format)) {
                    text.default_format = f->first;
                    if (text.doc.text.empty()) {
                        text.doc.end_char = text.format_index(f->first);
                        text.insertion.reset();
                    }
                }
    }
    if (mask & bit_para_format) {
        m.write<Va>(page.address, 0);
        if (!Word(self.method(c, window.host, host_para_format, {page.address})))
            if (const Va format = m.read<Va>(page.address))
                if (const auto p = text.read_para(c, format, ParaFormat{}); p && text.doc.text.empty())
                    text.doc.end_para = text.doc.intern(p->first);
    }
    text.layout_valid = false;
    text.needs_paint = true;
}

// HRESULT CreateTextServices(IUnknown* outer, ITextHost* host, IUnknown** out)
Va Services::Impl::create_services(Call& c) {
    const Va outer = c.arg(0), host = c.arg(1), out = c.arg(2);
    if (!out) return hr::pointer;
    c.memory.write<Va>(out, 0);
    if (!host) return hr::pointer;
    const auto text = std::make_shared<Text>(0x9cu, es_multiline, std::u16string_view{});
    const auto node = create(c, Node::Kind::text, {Table::unknown, Table::services, Table::ole, Table::document}, text);
    node->outer = outer;
    node->windowless = std::make_shared<Windowless>();
    node->windowless->host = host;
    text->com_object = node->base;
    text->limit = 0x7fffffff;
    text->enter = [this, window = node->windowless, raw = text.get()](Call& call, const Control::Visitor& visitor) {
        visit_windowless(call, window, *raw, visitor);
    };
    Word bits = 0;
    {
        Block page(*this, c, 8);
        if (!Word(self.method(c, host, host_property_bits, {bit_all, page.address}))) bits = c.memory.read<Word>(page.address);
    }
    host_properties(c, *node->windowless, *text, bit_all, bits);
    c.memory.write(out, *node->face(Table::unknown));
    return hr::ok;
}

Va Services::Impl::services(Call& c, const Ref& node, unsigned slot) {
    auto& m = c.memory;
    auto& text = *node->text;
    const auto window = node->windowless;
    if (!window) return hr::invalid;
    const Va host_object = window->host;
    switch (slot) {
    case 3: { // TxSendMessage(message, wparam, lparam, result)
        const Word id = Word(c.arg(1));
        const Va w = c.arg(2), l = c.arg(3), out = c.arg(4);
        if (id == wm_setfocus || id == wm_killfocus) {
            window->ui_active = id == wm_setfocus;
            text.caret_shown = false;
        }
        std::optional<Va> result;
        const auto status = visit(c, text, [&](Host& host) -> Word {
            result = text.message(host, id, w, l);
            return hr::ok;
        });
        if (status) return status;
        if (out) m.write<Va>(out, result.value_or(0));
        return result ? hr::ok : hr::no;      // S_FALSE asks for the default processing
    }
    case 4: { // TxDraw(aspect, index, pvAspect, ptd, hdc, hicTarget, bounds, windowBounds, update, continue, cookie, view)
        if (Word(c.arg(1)) != 1) return hr::invalid; // DVASPECT_CONTENT
        Va dc = c.arg(5);
        const Va bounds = c.arg(7);
        const auto view = std::int32_t(c.arg(12));
        if (text.frozen && view == 0) return hr::unexpected;
        if (!bounds && !window->active) return hr::invalid;
        if (bounds && !dc) return hr::fail;
        std::optional<Rect> area;
        if (bounds) {
            const auto r = m.read<std::array<std::int32_t, 4>>(bounds);
            area = Rect{r[0], r[1], r[2], r[3]};
        }
        const bool own_dc = !dc;
        if (own_dc) dc = self.method(c, host_object, host_get_dc);
        if (text.frozen) return hr::ok;
        // The drawing itself needs the rectangle first; the active client
        // rectangle comes from the host.
        if (!area) {
            visit_windowless(c, window, text, [](Host&) {});
            area = window->area;
        }
        self.method(c, host_object, host_notify, {en_update, 0});
        const auto r = *area;
        self.draw(dc, r, text.transparent, [&](offscreen::Surface& page) {
            visit_windowless(c, window, text, [&](Host& host) {
                host.transparent = text.transparent;
                text.paint(host);
            }, &page, Rect{0, 0, r.right - r.left, r.bottom - r.top});
        });
        if (own_dc && dc) self.method(c, host_object, host_release_dc, {dc});
        return hr::ok;
    }
    case 5: case 6: { // TxGetHScroll, TxGetVScroll(min, max, position, page, enabled)
        const std::array<Va, 5> out{c.arg(1), c.arg(2), c.arg(3), c.arg(4), c.arg(5)};
        const bool vertical = slot == 6;
        std::array<std::int32_t, 5> values{};
        if (window->active && (window->style & (vertical ? ws_vscroll : ws_hscroll)))
            visit(c, text, [&](Host& host) -> Word {
                text.layout(host);
                const auto r = text.text_rect(host);
                const int page = vertical ? r.bottom - r.top : r.right - r.left;
                const int content = vertical ? text.content_height : text.content_width;
                const bool enabled = content > page;
                values = {0, enabled ? content : 0, vertical ? text.scroll_y : text.scroll_x, page, enabled};
                return hr::ok;
            });
        for (std::size_t i = 0; i < out.size(); ++i) if (out[i]) m.write(out[i], values[i]);
        return hr::ok;
    }
    case 7: { // OnTxSetCursor
        const Va cursor = self.system(c, "LoadCursorW", {0, 32513}); // IDC_IBEAM
        self.method(c, host_object, host_set_cursor, {cursor, 0});
        return hr::ok;
    }
    case 8: { // TxQueryHitPoint(aspect, index, pvAspect, ptd, hdc, hic, client, x, y, result)
        const Va client = c.arg(7), out = c.arg(10);
        if (!out) return hr::invalid;
        const auto x = std::int32_t(c.arg(8)), y = std::int32_t(c.arg(9));
        Rect r = window->area;
        if (client) {
            const auto v = m.read<std::array<std::int32_t, 4>>(client);
            r = {v[0], v[1], v[2], v[3]};
        }
        m.write<Word>(out, r.contains(x, y) ? (text.transparent ? 1 : 3) : 0); // TXTHITRESULT_*
        return hr::ok;
    }
    case 9: // OnTxInPlaceActivate(client)
        if (const Va client = c.arg(1)) {
            const auto v = m.read<std::array<std::int32_t, 4>>(client);
            window->area = {v[0], v[1], v[2], v[3]};
        }
        window->active = true;
        text.layout_valid = false;
        text.needs_paint = true;
        return hr::ok;
    case 10: window->active = window->ui_active = false; return hr::ok;
    case 11: window->ui_active = true; text.caret_shown = false; return hr::ok;
    case 12: window->ui_active = false; return hr::ok;
    case 13: // TxGetText
        if (!c.arg(1)) return hr::invalid;
        m.write(c.arg(1), bstr(c, text.doc.range(0, text.doc.size())));
        return hr::ok;
    case 14: { // TxSetText
        const auto content = c.arg(1) ? c.wide(c.arg(1), 1u << 24) : std::u16string{};
        return visit(c, text, [&](Host& host) -> Word {
            text.set_text(content, false);
            text.scroll_x = text.scroll_y = 0;
            text.show_caret(host);
            text.after_change(host, true);
            return hr::ok;
        });
    }
    case 15: { // TxGetCurTargetX
        const Va out = c.arg(1);
        if (!out) return hr::invalid;
        return visit(c, text, [&](Host& host) -> Word {
            m.write<std::int32_t>(out, text.point_of(host, text.position()).first);
            return hr::ok;
        });
    }
    case 16: { // TxGetBaseLinePos
        const Va out = c.arg(1);
        if (!out) return hr::invalid;
        return visit(c, text, [&](Host& host) -> Word {
            text.layout(host);
            m.write<std::int32_t>(out, text.lines.front().ascent);
            return hr::ok;
        });
    }
    case 17: { // TxGetNaturalSize(aspect, hdc, hic, ptd, mode, extent, width, height)
        const Word mode = Word(c.arg(5));
        const Va width = c.arg(7), height = c.arg(8);
        if (!width || !height || (mode != 1 && mode != 2)) return hr::invalid;
        const auto asked = m.read<std::int32_t>(width);
        visit_windowless(c, window, text, [&](Host& host) {
            text.layout(host);
            const auto extra = text.margin_left + text.margin_right;
            m.write<std::int32_t>(width, std::min(asked > 0 ? asked : 0x7fffffff, text.content_width + extra));
            m.write<std::int32_t>(height, text.content_height + text.margin_top);
        }, nullptr, Rect{0, 0, asked > 0 ? asked : 32767, 32767});
        text.layout_valid = false;
        return hr::ok;
    }
    case 18: if (c.arg(1)) m.write<Va>(c.arg(1), 0); return hr::not_implemented; // TxGetDropTarget
    case 19: // OnTxPropertyBitsChange(mask, bits)
        host_properties(c, *window, text, Word(c.arg(1)), Word(c.arg(2)));
        return hr::ok;
    case 20: // TxGetCachedSize
        if (!c.arg(1) || !c.arg(2)) return hr::invalid;
        m.write<Word>(c.arg(1), Word(window->area.right - window->area.left));
        m.write<Word>(c.arg(2), Word(window->area.bottom - window->area.top));
        return hr::ok;
    default: return hr::not_implemented;
    }
}

void Services::draw(Va dc, Rect r, bool transparent, const std::function<void(offscreen::Surface&)>& paint) {
    const int width = r.right - r.left, height = r.bottom - r.top;
    const auto& hook = hooks_.draw;
    if (!hook || width <= 0 || height <= 0 || width > 16384 || height > 16384) return;
    offscreen::Surface page(width, height, nullptr, 0, 0, true);
    std::vector<Color> row(static_cast<std::size_t>(width));
    auto each_row = [&](offscreen::Surface& surface, int left, int top, const auto& visit_row) {
        const Rect target{left + r.left, top + r.top, left + r.right, top + r.bottom}, whole = surface.area();
        const int x0 = std::max(target.left, whole.left), x1 = std::min(target.right, whole.right);
        if (x0 >= x1) return;
        const int px = x0 - target.left;
        for (int y = std::max(target.top, whole.top); y < std::min(target.bottom, whole.bottom); ++y)
            visit_row(y, x0, x1, y - target.top, px);
    };
    if (transparent) {
        hook(dc, [&](offscreen::Surface& surface, std::span<const Rect>, int left, int top) {
            each_row(surface, left, top, [&](int y, int x0, int x1, int py, int px) {
                const auto span = std::span(row).first(std::size_t(x1 - x0));
                surface.read({x0, y, x1, y + 1}, span);
                page.write({px, py, px + (x1 - x0), py + 1}, span);
            });
        });
    }
    paint(page);
    hook(dc, [&](offscreen::Surface& surface, std::span<const Rect> clip, int left, int top) {
        each_row(surface, left, top, [&](int y, int x0, int x1, int py, int px) {
            bool loaded = false;
            for (const auto& part : clip) {
                if (y < part.top || y >= part.bottom) continue;
                const int a = std::max(x0, part.left), b = std::min(x1, part.right);
                if (a < b) {
                    if (!loaded) {
                        page.read({px, py, px + (x1 - x0), py + 1}, std::span(row).first(std::size_t(x1 - x0)));
                        loaded = true;
                    }
                    surface.write({a, y, b, y + 1},
                                  std::span<const Color>(row).subspan(std::size_t(a - x0), std::size_t(b - a)));
                }
            }
        });
        surface.present();
    });
}

} // namespace transmute::win64::richedit
