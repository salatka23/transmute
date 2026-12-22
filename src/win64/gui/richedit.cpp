#include "win64/gui/richedit.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/gui/richedit_model.hpp"
#include "win64/gui/richedit_rtf.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <utility>
#include <vector>

namespace transmute::win64::richedit {

namespace {

using offscreen::Rect;
using offscreen::Color;

// Messages (WM_USER based ones are from richedit.h's documented values).
enum : Word {
    wm_settext = 0x0c, wm_gettext = 0x0d, wm_gettextlength = 0x0e, wm_paint = 0x0f, wm_erasebkgnd = 0x14,
    wm_setfont = 0x30, wm_getfont = 0x31, wm_getdlgcode = 0x87, wm_keydown = 0x100, wm_char = 0x102,
    wm_hscroll = 0x114, wm_vscroll = 0x115, wm_mousemove = 0x200, wm_lbuttondown = 0x201,
    wm_lbuttonup = 0x202, wm_lbuttondblclk = 0x203, wm_mousewheel = 0x20a, wm_setfocus = 7,
    wm_killfocus = 8, wm_size = 5, wm_create = 1, wm_cut = 0x300, wm_copy = 0x301, wm_paste = 0x302,
    wm_clear = 0x303, wm_undo = 0x304, wm_setcursor = 0x20, wm_rbuttondown = 0x204, wm_rbuttonup = 0x205,
    wm_enable = 0x0a, wm_stylechanged = 0x7d,
    em_getsel = 0xb0, em_setsel = 0xb1, em_getrect = 0xb2, em_setrect = 0xb3, em_setrectnp = 0xb4,
    em_scroll = 0xb5, em_linescroll = 0xb6, em_scrollcaret = 0xb7, em_getmodify = 0xb8, em_setmodify = 0xb9,
    em_getlinecount = 0xba, em_lineindex = 0xbb, em_getthumb = 0xbe, em_linelength = 0xc1,
    em_replacesel = 0xc2, em_getline = 0xc4, em_limittext = 0xc5, em_canundo = 0xc6, em_undo = 0xc7,
    em_linefromchar = 0xc9, em_settabstops = 0xcb, em_setpasswordchar = 0xcc, em_emptyundobuffer = 0xcd,
    em_getfirstvisibleline = 0xce, em_setreadonly = 0xcf, em_getpasswordchar = 0xd2, em_setmargins = 0xd3,
    em_getmargins = 0xd4, em_getlimittext = 0xd5, em_posfromchar = 0xd6, em_charfrompos = 0xd7,
    em_canpaste = 0x432, em_displayband = 0x433, em_exgetsel = 0x434, em_exlimittext = 0x435,
    em_exlinefromchar = 0x436, em_exsetsel = 0x437, em_findtext = 0x438, em_formatrange = 0x439,
    em_getcharformat = 0x43a, em_geteventmask = 0x43b, em_getoleinterface = 0x43c, em_getparaformat = 0x43d,
    em_getseltext = 0x43e, em_hideselection = 0x43f, em_pastespecial = 0x440, em_requestresize = 0x441,
    em_selectiontype = 0x442, em_setbkgndcolor = 0x443, em_setcharformat = 0x444, em_seteventmask = 0x445,
    em_setolecallback = 0x446, em_setparaformat = 0x447, em_settargetdevice = 0x448, em_streamin = 0x449,
    em_streamout = 0x44a, em_gettextrange = 0x44b, em_findwordbreak = 0x44c, em_setoptions = 0x44d,
    em_getoptions = 0x44e, em_findtextex = 0x44f, em_getwordbreakprocex = 0x450,
    em_setwordbreakprocex = 0x451, em_setundolimit = 0x452, em_redo = 0x454, em_canredo = 0x455,
    em_getundoname = 0x456, em_getredoname = 0x457, em_stopgrouptyping = 0x458, em_settextmode = 0x459,
    em_gettextmode = 0x45a, em_autourldetect = 0x45b, em_getautourldetect = 0x45c, em_gettextex = 0x45e,
    em_gettextlengthex = 0x45f, em_showscrollbar = 0x460, em_settextex = 0x461, em_setpunctuation = 0x464,
    em_getpunctuation = 0x465, em_setwordwrapmode = 0x466, em_getwordwrapmode = 0x467,
    em_setimecolor = 0x468, em_getimecolor = 0x469, em_setimeoptions = 0x46a, em_getimeoptions = 0x46b,
    em_setlangoptions = 0x478, em_getlangoptions = 0x479, em_getimecompmode = 0x47a, em_findtextw = 0x47b,
    em_findtextexw = 0x47c, em_settypographyoptions = 0x4ca, em_gettypographyoptions = 0x4cb,
    em_seteditstyle = 0x4cc, em_geteditstyle = 0x4cd, em_getscrollpos = 0x4dd, em_setscrollpos = 0x4de,
    em_setfontsize = 0x4df, em_getzoom = 0x4e0, em_setzoom = 0x4e1,
};

// Notifications and event mask bits.
enum : Word {
    en_setfocus = 0x100, en_killfocus = 0x200, en_change = 0x300, en_update = 0x400, en_maxtext = 0x501,
    en_hscroll = 0x601, en_vscroll = 0x602, en_msgfilter = 0x700, en_requestresize = 0x701,
    en_selchange = 0x702, en_protected = 0x704, en_link = 0x70b,
    enm_change = 1, enm_update = 2, enm_scroll = 4, enm_keyevents = 0x10000, enm_mouseevents = 0x20000,
    enm_requestresize = 0x40000, enm_selchange = 0x80000, enm_link = 0x4000000,
};

// Window styles.
enum : Word {
    es_center = 1, es_right = 2, es_multiline = 4, es_password = 0x20, es_autovscroll = 0x40,
    es_autohscroll = 0x80, es_nohidesel = 0x100, es_readonly = 0x800, es_wantreturn = 0x1000,
    es_selectionbar = 0x01000000, ws_hscroll = 0x100000, ws_vscroll = 0x200000, ws_disabled = 0x08000000,
};

constexpr int twips_per_pixel = 15;           // 1440 twips per inch at 96 DPI

bool monospace(const CharFormat& f) {
    std::u16string name;
    for (auto c : f.face) name.push_back(c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c);
    return (f.pitch & 3) == 1 || name == u"courier new" || name == u"consolas" || name == u"courier" ||
           name == u"lucida console" || name == u"fixedsys" || name == u"terminal" || name == u"monospace";
}

offscreen::Style style_of(const CharFormat& f) {
    offscreen::Style s;
    int px = std::max(1, (f.height + twips_per_pixel / 2) / twips_per_pixel);
    if (f.effects & cfm_subscript) px = std::max(1, px * 2 / 3);
    s.height = -px;
    s.weight = (f.effects & cfm_bold) ? std::max<int>(700, f.weight) : (f.weight ? f.weight : 400);
    s.italic = f.effects & cfm_italic;
    s.underline = (f.effects & (cfm_underline | cfm_link)) != 0;
    s.strike = f.effects & cfm_strikeout;
    s.mono = monospace(f);
    return s;
}

struct Run { std::size_t start, end; offscreen::Style style; Color ink, back; bool back_set; int rise; };

struct Line {
    std::size_t start{}, end{};               // text range, excluding the paragraph mark
    std::size_t next{};                       // the first position of the next line
    int y{}, height{}, ascent{}, left{};
    std::vector<int> x;                       // boundaries, x[i] is the left of start+i
    std::vector<Run> runs;
};

Word read32(Memory& m, Va a) { return m.read<Word>(a); }

} // namespace

struct Control::Impl {
    Document doc;
    bool legacy{}, unicode{true};
    Word style{};
    // Selection: anchor and caret (the active end).
    std::size_t anchor{}, caret{};
    std::optional<CharFormat> insertion;      // set by SCF_SELECTION on an empty selection
    CharFormat default_format;
    Word event_mask{};
    Word options{};
    std::size_t limit{32767};
    bool modified{}, hide_selection{}, auto_url{};
    Word background{0xffffff};
    bool system_background{true};
    Va font_handle{};
    char16_t password{};
    std::deque<Change> undo, redo;
    std::size_t undo_limit{100};
    bool grouping{};                          // the last undo record accepts typing
    Word text_mode{2 | 8 | 32};               // TM_RICHTEXT | TM_MULTILEVELUNDO | TM_MULTICODEPAGE
    Word edit_style{}, lang_options{}, typography{}, punctuation{}, ime_options{};
    Word zoom_numerator{}, zoom_denominator{};
    bool wrap{true};
    Va ole_callback{};
    Rect format_rect{};
    bool rect_set{};
    int margin_left{1}, margin_right{1};
    // Layout, rebuilt lazily.
    std::vector<Line> lines;
    bool layout_valid{};
    int layout_width{-1};
    int scroll_x{}, scroll_y{};
    int content_height{}, content_width{};
    bool needs_paint{true};
    bool dragging{};
    std::pair<std::size_t, std::size_t> last_selection{0, 0};
    std::size_t link_start{}, link_end{};

    Impl(Word atom, Word window_style, std::u16string_view title) {
        legacy = atom == 0x9f;
        unicode = atom != 0x9d && atom != 0x9f;
        style = window_style;
        // Decided once: a later change of the window style does not matter.
        wrap = !(style & (legacy ? es_autohscroll : es_autohscroll | ws_hscroll));
        doc.crlf = legacy;
        if (legacy) limit = 32767;
        else limit = 32767;
        options = window_style & (es_autovscroll | es_autohscroll | es_nohidesel | es_readonly |
                                  es_wantreturn | es_selectionbar);
        if (!title.empty()) set_text(title, false);
        last_selection = {0, 0};
    }

    // ------------------------------------------------------------ formats

    std::uint16_t format_index(const CharFormat& f) { return doc.intern(f); }
    const CharFormat& char_at(std::size_t p) const { return doc.char_table[doc.chars[p]]; }

    CharFormat insertion_format() const {
        if (insertion) return *insertion;
        const auto at = std::min(anchor, caret);
        if (doc.text.empty()) return default_format;
        // The format of the preceding character continues, except at the
        // start of a paragraph, which takes the following one.
        if (at > 0 && doc.text[at - 1] != u'\r') return char_at(at - 1);
        if (at < doc.text.size()) return char_at(at);
        return char_at(at - 1);
    }

    std::size_t start() const { return std::min(anchor, caret); }
    std::size_t end() const { return std::max(anchor, caret); }
    bool read_only() const { return style & es_readonly; }
    bool multiline() const { return style & es_multiline; }

    // ------------------------------------------------------------- editing

    void remember(Change change, int kind, bool typing) {
        change.kind = kind;
        change.typing = typing;
        change.anchor = anchor;
        change.caret = caret;
        redo.clear();
        if (!undo_limit) return;
        if (typing && grouping && !undo.empty() && undo.back().typing &&
            undo.back().start + undo.back().count == change.start && change.text.empty()) {
            undo.back().count += change.count;
            return;
        }
        undo.push_back(std::move(change));
        while (undo.size() > undo_limit) undo.pop_front();
        grouping = typing;
    }

    std::u16string normalize(std::u16string_view text) const {
        std::u16string out;
        out.reserve(text.size());
        for (std::size_t i = 0; i < text.size(); ++i) {
            const auto c = text[i];
            if (legacy) {
                // RichEdit 1.0 keeps paragraph breaks as CR LF.
                if (c == u'\r' && i + 1 < text.size() && text[i + 1] == u'\n') { out += u"\r\n"; ++i; }
                else if (c == u'\n' || c == u'\r') out += u"\r\n";
                else out.push_back(c);
                continue;
            }
            if (c == u'\r' && i + 1 < text.size() && text[i + 1] == u'\n') { out.push_back(u'\r'); ++i; }
            else if (c == u'\n') out.push_back(u'\r');
            else out.push_back(c);
        }
        if (!multiline()) {
            // A single-line control keeps the text before the first break.
            if (auto at = out.find(u'\r'); at != out.npos) out.resize(at);
        }
        return out;
    }

    // Replaces the selection. Returns false when nothing could be inserted.
    bool replace_selection(std::u16string_view raw, bool undoable, int kind, bool typing, Host* host,
                           std::optional<CharFormat> format = {}) {
        auto text = normalize(raw);
        const auto at = start(), count = end() - start();
        const auto retained = doc.size() - count;
        const auto room = limit > retained ? limit - retained : 0;
        bool truncated = false;
        if (text.size() > room) {
            text.resize(room);
            if (!text.empty() && acp::high(text.back())) text.pop_back();
            truncated = true;
        }
        if (!count && text.empty()) {
            if (truncated && host) command(*host, en_maxtext);
            return false;
        }
        const auto f = format ? *format : insertion_format();
        auto change = doc.replace(at, count, text, format_index(f));
        if (undoable) remember(std::move(change), kind, typing);
        else { undo.clear(); redo.clear(); grouping = false; }
        anchor = caret = at + text.size();
        insertion.reset();
        modified = true;
        changed();
        if (truncated && host) command(*host, en_maxtext);
        return true;
    }

    void set_text(std::u16string_view raw, bool keep_undo) {
        anchor = 0;
        caret = doc.size();
        insertion.reset();
        const auto saved = default_format;
        replace_selection(raw, keep_undo, 0, false, nullptr, saved);
        anchor = caret = 0;
        modified = false;
    }

    void changed() {
        layout_valid = false;
        needs_paint = true;
        if (auto_url) detect_urls();
    }

    // EM_AUTOURLDETECT: URLs carry the link effect while detection is on.
    void detect_urls() {
        static constexpr std::u16string_view schemes[]{
            u"http:", u"https:", u"ftp:", u"file:", u"mailto:", u"news:", u"gopher:", u"telnet:",
            u"nntp:", u"prospero:", u"wais:", u"notes:", u"www."};
        const auto& t = doc.text;
        std::vector<bool> link(t.size(), false);
        auto boundary = [&](std::size_t i) { return i == 0 || t[i - 1] == u' ' || t[i - 1] == u'\r' ||
                                                     t[i - 1] == u'\t' || t[i - 1] == u'(' || t[i - 1] == u'<' ||
                                                     t[i - 1] == u'"' || t[i - 1] == 0x0b; };
        for (std::size_t i = 0; i < t.size(); ++i) {
            if (!boundary(i)) continue;
            for (auto s : schemes) {
                if (i + s.size() >= t.size()) continue;
                bool match = true;
                for (std::size_t k = 0; k < s.size() && match; ++k)
                    match = Document::fold(t[i + k]) == s[k];
                if (!match) continue;
                std::size_t e = i + s.size();
                while (e < t.size() && t[e] > u' ' && t[e] != u'"' && t[e] != u'<' && t[e] != u'>' && t[e] != 0x0b) ++e;
                while (e > i + s.size() && (t[e - 1] == u'.' || t[e - 1] == u',' || t[e - 1] == u')' ||
                                            t[e - 1] == u';' || t[e - 1] == u'!' || t[e - 1] == u'?')) --e;
                if (e == i + s.size()) break;
                std::fill(link.begin() + i, link.begin() + e, true);
                i = e;
                break;
            }
        }
        for (std::size_t i = 0; i < t.size(); ++i) {
            const bool has = char_at(i).effects & cfm_link;
            if (has == link[i]) continue;
            auto f = char_at(i);
            f.effects = link[i] ? f.effects | cfm_link : f.effects & ~cfm_link;
            doc.chars[i] = format_index(f);
        }
    }

    void select(long from, long to) {
        const long size = long(doc.size());
        if (from == -1) { anchor = caret = end(); return; }
        if (from == 0 && to == -1) { anchor = 0; caret = doc.size(); return; }
        if (to < 0 || to > size) to = size;
        from = std::clamp(from, 0L, size);
        to = std::clamp(to, 0L, size);
        anchor = std::size_t(from);
        caret = std::size_t(to);
        if (legacy) {
            // A selection end never splits a CR LF pair.
            auto fix = [&](std::size_t& p) { if (p > 0 && p < doc.size() && doc.text[p] == u'\n' && doc.text[p - 1] == u'\r') ++p; };
            fix(anchor);
            fix(caret);
        }
        insertion.reset();
        grouping = false;
    }

    // ------------------------------------------------------------- layout

    Rect text_rect(const Host& host) const {
        if (rect_set) return format_rect;
        Rect r = host.area;
        r.left += margin_left;
        r.right -= margin_right;
        r.top += 1;
        if (r.right < r.left) r.right = r.left;
        return r;
    }

    int tab_width() const { return 720 / twips_per_pixel; }

    void layout(Host& host) {
        const auto r = text_rect(host);
        const int width = std::max(1, r.right - r.left);
        if (layout_valid && layout_width == width) return;
        layout_width = width;
        layout_valid = true;
        lines.clear();
        const bool wrapping = wrap && multiline();
        int y = 0;
        content_width = 0;
        std::size_t p = 0;
        const auto& text = doc.text;
        for (;;) {
            const auto para_end = doc.paragraph_end(p);
            const auto mark = doc.mark_length(para_end);
            const auto& pf = doc.para_table[doc.para_at(p)];
            const int first_indent = pf.start / twips_per_pixel;
            const int rest_indent = (pf.start + pf.offset) / twips_per_pixel;
            const int right_indent = pf.right / twips_per_pixel;
            y += pf.before / twips_per_pixel;
            // Measure the paragraph run by run.
            std::vector<int> advance;          // per position advance
            std::vector<Run> runs;
            std::size_t i = p;
            while (i < para_end) {
                std::size_t j = i;
                const auto format = doc.chars[i];
                while (j < para_end && doc.chars[j] == format && text[j] != u'\t') ++j;
                if (j == i) j = i + 1;         // a tab on its own
                const auto& f = doc.char_table[format];
                Run run{i, j, style_of(f), (f.effects & cfe_autocolor) ? 0u : f.color,
                        (f.effects & cfe_autobackcolor) ? 0u : f.back, !(f.effects & cfe_autobackcolor),
                        f.offset / twips_per_pixel};
                if ((f.effects & cfm_link) && (f.effects & cfe_autocolor)) run.ink = 0xcc6600;
                if (text[i] == u'\t') advance.push_back(0);
                else {
                    std::u16string piece = password ? std::u16string(j - i, password) : text.substr(i, j - i);
                    std::vector<int> widths(piece.size());
                    host.canvas.measure(piece, run.style, widths);
                    int previous = 0;
                    for (auto w : widths) { advance.push_back(std::max(0, w - previous)); previous = std::max(previous, w); }
                }
                runs.push_back(run);
                i = j;
            }
            // The paragraph mark's format sets the height of an empty line.
            const auto& mark_format = para_end < text.size() ? char_at(para_end)
                                       : (text.empty() ? insertion_format() : char_at(text.size() - 1));
            const auto mark_metrics = offscreen::metrics(style_of(mark_format));
            std::size_t line_start = p;
            bool first = true;
            do {
                const int indent = first ? first_indent : rest_indent;
                const int available = std::max(1, width - indent - right_indent);
                int x = 0;
                std::size_t k = line_start, last_break = std::string::npos;
                while (k < para_end) {
                    int w = advance[k - p];
                    if (text[k] == u'\t') {
                        const int tab = tab_width();
                        int stop = (x / tab + 1) * tab;
                        for (auto t : pf.tabs) {
                            const int tx = t / twips_per_pixel - indent;
                            if (tx > x) { stop = tx; break; }
                        }
                        w = stop - x;
                        advance[k - p] = w;
                    }
                    if (wrapping && x + w > available && k > line_start) {
                        if (text[k] == u' ') { ++k; while (k < para_end && text[k] == u' ') ++k; last_break = k; }
                        break;
                    }
                    x += w;
                    if (text[k] == u' ' || text[k] == u'\t' || text[k] == u'-') last_break = k + 1;
                    ++k;
                }
                std::size_t line_end = k;
                if (k < para_end && wrapping && last_break != std::string::npos && last_break > line_start &&
                    last_break <= k)
                    line_end = last_break;
                Line line;
                line.start = line_start;
                line.end = line_end;
                line.next = line_end;
                int ascent = 0, descent = 0;
                line.x.push_back(0);
                int pos = 0;
                for (std::size_t q = line_start; q < line_end; ++q) {
                    pos += advance[q - p];
                    line.x.push_back(pos);
                }
                for (const auto& run : runs) {
                    if (run.end <= line_start || run.start >= line_end) continue;
                    const auto m = offscreen::metrics(run.style);
                    ascent = std::max(ascent, m.ascent + std::max(0, run.rise));
                    descent = std::max(descent, m.descent + std::max(0, -run.rise));
                    Run piece = run;
                    piece.start = std::max(run.start, line_start);
                    piece.end = std::min(run.end, line_end);
                    line.runs.push_back(piece);
                }
                if (line.runs.empty()) {
                    ascent = mark_metrics.ascent;
                    descent = mark_metrics.descent;
                }
                line.ascent = ascent;
                line.height = std::max(1, ascent + descent);
                if (pf.rule == 4 && pf.line) line.height = std::max(line.height, pf.line / twips_per_pixel);
                if (pf.rule == 3 && pf.line) line.height = std::abs(pf.line) / twips_per_pixel;
                if (pf.rule == 1) line.height = line.height * 3 / 2;
                if (pf.rule == 2) line.height *= 2;
                line.y = y;
                const int used = pos;
                line.left = indent;
                if (pf.alignment == 2 || (style & es_right)) line.left = std::max(indent, available + indent - used);
                else if (pf.alignment == 3 || (style & es_center)) line.left = indent + std::max(0, (available - used) / 2);
                content_width = std::max(content_width, line.left + used);
                y += line.height;
                const bool last_of_paragraph = line_end >= para_end;
                if (last_of_paragraph) line.next = para_end + mark;
                lines.push_back(std::move(line));
                line_start = line_end;
                first = false;
                if (!multiline()) break;
            } while (line_start < para_end);
            y += pf.after / twips_per_pixel;
            if (!multiline() || para_end >= text.size()) break;
            p = para_end + mark;
            if (p >= text.size() && mark) {
                // The paragraph after the last mark is empty.
                const auto& f = doc.char_table[doc.chars[text.size() - 1]];
                const auto m = offscreen::metrics(style_of(f));
                Line empty;
                empty.start = empty.end = empty.next = text.size();
                empty.y = y;
                empty.ascent = m.ascent;
                empty.height = m.ascent + m.descent;
                empty.x = {0};
                const auto& epf = doc.para_table[doc.end_para];
                empty.left = epf.start / twips_per_pixel;
                lines.push_back(std::move(empty));
                y += lines.back().height;
                break;
            }
        }
        content_height = y;
    }

    std::size_t line_of(std::size_t p) const {
        for (std::size_t i = 0; i < lines.size(); ++i)
            if (p < lines[i].next || i + 1 == lines.size()) {
                if (p < lines[i].start && i) return i - 1;
                return i;
            }
        return 0;
    }

    // Client coordinates of a position's leading edge.
    std::pair<int, int> point_of(Host& host, std::size_t p) {
        layout(host);
        const auto r = text_rect(host);
        const auto& line = lines[line_of(p)];
        const auto offset = std::min(p, line.end) - line.start;
        return {r.left + line.left + line.x[std::min(offset, line.x.size() - 1)] - scroll_x, r.top + line.y - scroll_y};
    }

    std::size_t position_at(Host& host, int x, int y) {
        layout(host);
        const auto r = text_rect(host);
        y += scroll_y - r.top;
        x += scroll_x - r.left;
        std::size_t index = 0;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            index = i;
            if (y < lines[i].y + lines[i].height) break;
        }
        const auto& line = lines[index];
        x -= line.left;
        for (std::size_t k = 0; k + 1 < line.x.size(); ++k)
            if (x < (line.x[k] + line.x[k + 1]) / 2) return line.start + k;
        return line.end;
    }

    int first_visible_line() const {
        for (std::size_t i = 0; i < lines.size(); ++i)
            if (lines[i].y + lines[i].height > scroll_y) return int(i);
        return lines.empty() ? 0 : int(lines.size() - 1);
    }

    void clamp_scroll(Host& host) {
        const auto r = text_rect(host);
        const int view = std::max(1, r.bottom - r.top);
        int maximum = std::max(0, content_height - (lines.empty() ? 0 : lines.back().height));
        if (!multiline()) maximum = 0;
        scroll_y = std::clamp(scroll_y, 0, std::max(maximum, content_height - view > 0 ? content_height - view : 0) ?
                                            maximum : 0);
        scroll_x = std::max(0, scroll_x);
        update_scrollbars(host);
    }

    void update_scrollbars(Host& host) {
        if (!host.scrollbar) return;
        const auto r = text_rect(host);
        if (style & ws_vscroll)
            host.scrollbar(1, 0, std::max(0, content_height - 1), unsigned(std::max(1, r.bottom - r.top)), scroll_y);
        if (style & ws_hscroll)
            host.scrollbar(0, 0, std::max(0, content_width - 1), unsigned(std::max(1, r.right - r.left)), scroll_x);
    }

    // Scrolls so the caret is inside the formatting rectangle.
    void show_caret(Host& host) {
        layout(host);
        const auto r = text_rect(host);
        const auto& line = lines[line_of(caret)];
        const int view = std::max(1, r.bottom - r.top);
        if (line.y < scroll_y) scroll_y = line.y;
        else if (line.y + line.height > scroll_y + view) scroll_y = line.y + line.height - view;
        const auto offset = std::min(caret, line.end) - line.start;
        const int x = line.left + line.x[std::min(offset, line.x.size() - 1)];
        const int width = std::max(1, r.right - r.left);
        if (x < scroll_x) scroll_x = std::max(0, x - width / 3);
        else if (x >= scroll_x + width) scroll_x = x - width + width / 3;
        scroll_y = std::max(0, scroll_y);
        update_scrollbars(host);
        needs_paint = true;
    }

    // ------------------------------------------------------------ drawing

    void paint(Host& host) {
        layout(host);
        auto& canvas = host.canvas;
        const Color back = background;
        canvas.fill(host.area, back);
        const auto r = text_rect(host);
        const std::array clip{Rect{std::max(r.left, host.area.left), std::max(r.top, host.area.top),
                                   std::min(r.right, host.area.right), std::min(r.bottom, host.area.bottom)}};
        const bool show_selection = !hide_selection && (host.focused || (options & es_nohidesel));
        const auto s = start(), e = end();
        for (const auto& line : lines) {
            const int top = r.top + line.y - scroll_y;
            if (top >= r.bottom) break;
            if (top + line.height <= r.top) continue;
            const int base = top + line.ascent;
            for (const auto& run : line.runs) {
                // Split each run at the selection boundaries.
                std::array<std::size_t, 4> cuts{run.start, std::clamp(s, run.start, run.end),
                                                std::clamp(e, run.start, run.end), run.end};
                for (int part = 0; part < 3; ++part) {
                    const auto a = cuts[part], b = cuts[part + 1];
                    if (a >= b) continue;
                    const bool selected = show_selection && part == 1 && s != e;
                    const int x0 = r.left + line.left + line.x[a - line.start] - scroll_x;
                    const int x1 = r.left + line.left + line.x[b - line.start] - scroll_x;
                    Color ink = run.ink, fill = run.back_set ? run.back : back;
                    if (selected) { ink = 0xffffff; fill = 0xd77800; }
                    if (selected || run.back_set) canvas.fill({x0, top, x1, top + line.height}, fill);
                    if (doc.text[a] == u'\t') continue;
                    std::u16string piece = password ? std::u16string(b - a, password) : doc.text.substr(a, b - a);
                    for (auto& ch : piece) if (ch == 0x0b) ch = u' ';
                    const auto m = offscreen::metrics(run.style);
                    canvas.text(clip, x0, base - m.ascent - run.rise, piece, ink, fill, false, run.style);
                }
            }
        }
        if (host.focused && s == e) {
            const auto [x, y] = point_of(host, caret);
            const auto& line = lines[line_of(caret)];
            canvas.fill({x, y, x + 1, y + line.height}, 0);
        }
        canvas.present();
        needs_paint = false;
    }

    // ------------------------------------------------------ notifications

    void command(Host& host, Word code) {
        if (host.parent) host.parent(0x111, (Va(code) << 16) | (host.id & 0xffff), host.hwnd);
    }

    Va notify(Host& host, Word code, const std::vector<std::uint8_t>& tail) {
        if (!host.parent) return 0;
        std::vector<std::uint8_t> record(24 + tail.size());
        std::memcpy(record.data(), &host.hwnd, 8);
        std::memcpy(record.data() + 8, &host.id, 8);
        std::memcpy(record.data() + 16, &code, 4);
        std::copy(tail.begin(), tail.end(), record.begin() + 24);
        const auto address = host.scratch(record.size());
        host.call.memory.write(address, record.data(), record.size());
        return host.parent(0x4e, host.id, address);
    }

    void after_change(Host& host, bool content) {
        if (content) {
            if (event_mask & enm_update) command(host, en_update);
            if (event_mask & enm_change) command(host, en_change);
            if (event_mask & enm_requestresize) request_resize(host);
        }
        selection_changed(host);
    }

    void selection_changed(Host& host) {
        const std::pair now{start(), end()};
        if (now == last_selection) return;
        last_selection = now;
        needs_paint = true;
        if (!(event_mask & enm_selchange)) return;
        std::vector<std::uint8_t> tail(16, 0);
        const std::int32_t range[2]{std::int32_t(now.first), std::int32_t(now.second)};
        std::memcpy(tail.data(), range, 8);
        const std::uint16_t type = now.first == now.second ? 0 : (now.second - now.first > 1 ? 5 : 1);
        std::memcpy(tail.data() + 8, &type, 2);
        notify(host, en_selchange, tail);
    }

    void request_resize(Host& host) {
        layout(host);
        const auto r = text_rect(host);
        const std::int32_t rect[4]{host.area.left, host.area.top, host.area.right,
                                   host.area.top + content_height + (r.top - host.area.top) +
                                   (host.area.bottom - r.bottom)};
        std::vector<std::uint8_t> tail(16);
        std::memcpy(tail.data(), rect, 16);
        notify(host, en_requestresize, tail);
    }

    // EN_MSGFILTER: a nonzero reply from the parent discards the input.
    bool filtered(Host& host, Word id, Va w, Va l) {
        const bool key = id >= 0x100 && id <= 0x109;
        const bool mouse = id >= 0x200 && id <= 0x20e;
        if (!((key && (event_mask & enm_keyevents)) || (mouse && (event_mask & enm_mouseevents)))) return false;
        // MSGFILTER (4-byte packed): msg@24, wParam@28, lParam@36.
        std::vector<std::uint8_t> tail(20);
        std::memcpy(tail.data(), &id, 4);
        std::memcpy(tail.data() + 4, &w, 8);
        std::memcpy(tail.data() + 12, &l, 8);
        return notify(host, en_msgfilter, tail) != 0;
    }

    bool link_event(Host& host, Word id, Va w, Va l, std::size_t at) {
        if (!(event_mask & enm_link) || at >= doc.size() || !(char_at(at).effects & cfm_link)) return false;
        std::size_t a = at, b = at;
        while (a > 0 && (char_at(a - 1).effects & cfm_link)) --a;
        while (b < doc.size() && (char_at(b).effects & cfm_link)) ++b;
        // ENLINK (4-byte packed): msg@24, wParam@28, lParam@36, chrg@44.
        std::vector<std::uint8_t> tail(28);
        std::memcpy(tail.data(), &id, 4);
        std::memcpy(tail.data() + 4, &w, 8);
        std::memcpy(tail.data() + 12, &l, 8);
        const std::int32_t range[2]{std::int32_t(a), std::int32_t(b)};
        std::memcpy(tail.data() + 20, range, 8);
        return notify(host, en_link, tail) != 0;
    }

    // -------------------------------------------------------- guest data

    std::u16string guest_string(Host& host, Va address, bool wide, std::size_t limit = 1u << 24) {
        if (!address) return {};
        if (wide) return host.call.wide(address, limit);
        return acp::decode(host.call.narrow(address, limit));
    }

    // Copies text with a terminator into a buffer of `count` characters.
    Va put_string(Host& host, Va address, std::size_t count, std::u16string_view text, bool wide) {
        if (!address || !count) return 0;
        auto& m = host.call.memory;
        if (wide) {
            const auto n = std::min(text.size(), count - 1);
            if (n) m.write(address, text.data(), n * 2);
            m.write<char16_t>(address + n * 2, 0);
            return n;
        }
        auto bytes = acp::encode(text);
        if (bytes.size() >= count) bytes.resize(count - 1);
        m.write(address, bytes.c_str(), bytes.size() + 1);
        return bytes.size();
    }

    // --------------------------------------------------------- CHARFORMAT

    static bool char_size(Word size) { return size == 60 || size == 92 || size == 84 || size == 116; }

    std::optional<std::pair<CharFormat, Word>> read_char(Host& host, Va address, const CharFormat& base) {
        if (!address) return {};
        auto& m = host.call.memory;
        const Word size = read32(m, address);
        if (!char_size(size)) return {};
        const bool wide = size == 92 || size == 116, second = size == 84 || size == 116;
        Word mask = read32(m, address + 4);
        if (!second) mask &= cfm_all;
        const Word effects = read32(m, address + 8);
        CharFormat f = base;
        const Word effect_bits = (second ? cfm_effects2 : 0x4000003fu) & mask;
        // CFM_COLOR controls CFE_AUTOCOLOR; CFM_BACKCOLOR controls CFE_AUTOBACKCOLOR.
        Word changing = effect_bits & ~(cfm_color | cfm_backcolor | cfm_subscript);
        f.effects = (f.effects & ~changing) | (effects & changing);
        if (mask & cfm_subscript) {
            const Word sub = effects & cfm_subscript;
            f.effects = (f.effects & ~cfm_subscript) | ((mask & cfm_subscript) == cfm_subscript ? sub : (sub & mask));
        }
        if (mask & cfm_color) {
            f.effects = (f.effects & ~cfe_autocolor) | (effects & cfe_autocolor);
            f.color = read32(m, address + 20) & 0xffffff;
        }
        if (mask & cfm_size) f.height = std::max(1, int(read32(m, address + 12)));
        if (mask & cfm_offset) f.offset = int(read32(m, address + 16));
        if (mask & cfm_charset) f.charset = m.read<std::uint8_t>(address + 24);
        if (mask & cfm_face) {
            f.pitch = m.read<std::uint8_t>(address + 25);
            std::u16string face;
            for (int i = 0; i < 32; ++i) {
                const char16_t c = wide ? m.read<char16_t>(address + 26 + 2 * i)
                                        : char16_t(m.read<std::uint8_t>(address + 26 + i));
                if (!c) break;
                face.push_back(c);
            }
            f.face = face;
        }
        if (mask & cfm_bold) f.weight = (effects & cfm_bold) ? 700 : 400;
        if (second) {
            const Va tail = address + (wide ? 90 : 58);
            if (mask & cfm_weight) {
                f.weight = m.read<std::uint16_t>(tail);
                f.effects = f.weight >= 551 ? f.effects | cfm_bold : f.effects & ~cfm_bold;
            }
            if (mask & cfm_spacing) f.spacing = m.read<std::int16_t>(tail + 2);
            if (mask & cfm_backcolor) {
                f.effects = (f.effects & ~cfe_autobackcolor) | (effects & cfe_autobackcolor);
                f.back = read32(m, tail + 6) & 0xffffff;
            }
            if (mask & cfm_lcid) f.lcid = read32(m, tail + 10);
            if (mask & cfm_style) f.style = m.read<std::int16_t>(tail + 18);
            if (mask & cfm_kerning) f.kerning = m.read<std::uint16_t>(tail + 20);
            if (mask & cfm_underlinetype) {
                f.underline_type = m.read<std::uint8_t>(tail + 22);
                if (f.underline_type) f.effects |= cfm_underline;
            }
            if (mask & cfm_animation) f.animation = m.read<std::uint8_t>(tail + 23);
            if (mask & cfm_revauthor) f.author = m.read<std::uint8_t>(tail + 24);
        }
        return std::pair{f, mask};
    }

    void write_char(Host& host, Va address, const CharFormat& f, Word mask) {
        auto& m = host.call.memory;
        const Word size = read32(m, address);
        const bool wide = size == 92 || size == 116, second = size == 84 || size == 116;
        std::vector<std::uint8_t> bytes(size, 0);
        auto put = [&](std::size_t at, auto value) { std::memcpy(bytes.data() + at, &value, sizeof value); };
        put(0, size);
        put(4, second ? (mask & cfm_all2) : (mask & cfm_all));
        Word effects = f.effects;
        if (!second) effects &= 0x4000003fu;
        put(8, effects);
        put(12, std::int32_t(f.height));
        put(16, std::int32_t(f.offset));
        put(20, Word(f.color));
        bytes[24] = f.charset;
        bytes[25] = f.pitch;
        if (wide) {
            for (std::size_t i = 0; i < std::min<std::size_t>(31, f.face.size()); ++i) put(26 + 2 * i, f.face[i]);
        } else {
            auto narrow = acp::encode(f.face);
            for (std::size_t i = 0; i < std::min<std::size_t>(31, narrow.size()); ++i) bytes[26 + i] = std::uint8_t(narrow[i]);
        }
        if (second) {
            const std::size_t tail = wide ? 90 : 58;
            put(tail, std::uint16_t(f.weight));
            put(tail + 2, std::int16_t(f.spacing));
            put(tail + 6, Word(f.back));
            put(tail + 10, Word(f.lcid));
            put(tail + 18, std::int16_t(f.style));
            put(tail + 20, std::uint16_t(f.kerning));
            bytes[tail + 22] = f.underline_type;
            bytes[tail + 23] = f.animation;
            bytes[tail + 24] = f.author;
        }
        m.write(address, bytes.data(), bytes.size());
    }

    // Mask bits for which every character in [a, b) agrees with `first`.
    Word agreement(std::size_t a, std::size_t b) const {
        Word mask = cfm_all2;
        if (a >= b) return mask;
        const auto& first = char_at(a);
        for (std::size_t i = a + 1; i < b; ++i) {
            const auto& f = char_at(i);
            if (&f == &first) continue;
            const Word diff = (f.effects ^ first.effects) & cfm_effects2;
            mask &= ~(diff & ~(cfe_autocolor | cfe_autobackcolor));
            if ((diff & cfe_autocolor) || f.color != first.color) mask &= ~cfm_color;
            if ((diff & cfe_autobackcolor) || f.back != first.back) mask &= ~cfm_backcolor;
            if (f.height != first.height) mask &= ~cfm_size;
            if (f.offset != first.offset) mask &= ~cfm_offset;
            if (f.face != first.face || f.pitch != first.pitch) mask &= ~cfm_face;
            if (f.charset != first.charset) mask &= ~cfm_charset;
            if (f.weight != first.weight) mask &= ~cfm_weight;
            if (f.spacing != first.spacing) mask &= ~cfm_spacing;
            if (f.lcid != first.lcid) mask &= ~cfm_lcid;
            if (f.underline_type != first.underline_type) mask &= ~cfm_underlinetype;
        }
        return mask;
    }

    Va set_char_format(Host& host, Va flags, Va address) {
        // SCF_SELECTION 1, SCF_WORD 2, SCF_ALL 4; 0 is SCF_DEFAULT.
        const Word scf = Word(flags);
        if (!address || !char_size(read32(host.call.memory, address))) return 0;
        auto apply = [&](const CharFormat& base) { return read_char(host, address, base); };
        if (scf & 4) {
            if (doc.size()) {
                auto change = doc.snapshot(0, doc.size());
                for (std::size_t i = 0; i < doc.size(); ++i)
                    if (auto f = apply(char_at(i))) doc.chars[i] = format_index(f->first);
                remember(std::move(change), 0, false);
            }
            if (auto f = apply(default_format)) {
                // The paragraph mark and an empty document take the format too.
                if (doc.text.empty()) default_format = f->first;
                insertion = f->first;
                if (doc.text.empty() || anchor == caret) insertion = f->first;
            }
            if (!doc.text.empty() && anchor == caret) insertion.reset();
            changed();
            return 1;
        }
        if (scf & 1) {
            auto a = start(), b = end();
            if (scf & 2 && a == b) {
                while (a > 0 && Document::word_char(doc.text[a - 1])) --a;
                while (b < doc.size() && Document::word_char(doc.text[b])) ++b;
            }
            if (a == b) {
                if (auto f = apply(insertion_format())) insertion = f->first;
                return 1;
            }
            if (read_only()) return 0;
            auto change = doc.snapshot(a, b);
            for (std::size_t i = a; i < b; ++i)
                if (auto f = apply(char_at(i))) doc.chars[i] = format_index(f->first);
            remember(std::move(change), 0, false);
            modified = true;
            changed();
            return 1;
        }
        // SCF_DEFAULT.
        if (auto f = apply(default_format)) {
            default_format = f->first;
            if (doc.text.empty()) insertion.reset();
            needs_paint = true;
            layout_valid = false;
            return 1;
        }
        return 0;
    }

    Va get_char_format(Host& host, Va flags, Va address) {
        if (!address || !char_size(read32(host.call.memory, address))) return 0;
        if (!(Word(flags) & 1)) {
            write_char(host, address, default_format, cfm_all2);
            return cfm_all2;
        }
        const auto a = start(), b = end();
        if (a == b) {
            write_char(host, address, insertion_format(), cfm_all2);
            return cfm_all2;
        }
        const auto mask = agreement(a, b);
        write_char(host, address, char_at(a), mask);
        return mask;
    }

    // --------------------------------------------------------- PARAFORMAT

    std::optional<std::pair<ParaFormat, Word>> read_para(Host& host, Va address, const ParaFormat& base) {
        if (!address) return {};
        auto& m = host.call.memory;
        const Word size = read32(m, address);
        if (size != 156 && size != 188) return {};
        Word mask = read32(m, address + 4);
        if (size == 156) mask &= pfm_all;
        ParaFormat p = base;
        if (mask & pfm_numbering) p.numbering = m.read<std::uint16_t>(address + 8);
        if (mask & pfm_rtlpara) p.effects = m.read<std::uint16_t>(address + 10);
        if (mask & pfm_startindent) p.start = std::int32_t(read32(m, address + 12));
        else if (mask & pfm_offsetindent) p.start += std::int32_t(read32(m, address + 12));
        if (mask & pfm_rightindent) p.right = std::int32_t(read32(m, address + 16));
        if (mask & pfm_offset) p.offset = std::int32_t(read32(m, address + 20));
        if (mask & pfm_alignment) {
            const auto a = m.read<std::uint16_t>(address + 24);
            if (a < 1 || a > 4) return {};
            p.alignment = a;
        }
        if (mask & pfm_tabstops) {
            const auto count = std::min<std::uint16_t>(32, m.read<std::uint16_t>(address + 26));
            p.tabs.clear();
            for (int i = 0; i < count; ++i) p.tabs.push_back(std::int32_t(read32(m, address + 28 + 4 * i)));
        }
        if (size == 188) {
            if (mask & pfm_spacebefore) p.before = std::int32_t(read32(m, address + 156));
            if (mask & pfm_spaceafter) p.after = std::int32_t(read32(m, address + 160));
            if (mask & pfm_linespacing) {
                p.line = std::int32_t(read32(m, address + 164));
                p.rule = m.read<std::uint8_t>(address + 170);
            }
            if (mask & pfm_style) p.style = m.read<std::int16_t>(address + 168);
            if (mask & pfm_shading) {
                p.shading_weight = m.read<std::uint16_t>(address + 172);
                p.shading_style = m.read<std::uint16_t>(address + 174);
            }
            if (mask & pfm_numberingstart) p.numbering_start = m.read<std::uint16_t>(address + 176);
            if (mask & pfm_numberingstyle) p.numbering_style = m.read<std::uint16_t>(address + 178);
            if (mask & pfm_numberingtab) p.numbering_tab = m.read<std::uint16_t>(address + 180);
            if (mask & pfm_border) {
                p.border_space = m.read<std::uint16_t>(address + 182);
                p.border_width = m.read<std::uint16_t>(address + 184);
                p.borders = m.read<std::uint16_t>(address + 186);
            }
        }
        return std::pair{p, mask};
    }

    void write_para(Host& host, Va address, const ParaFormat& p, Word mask) {
        auto& m = host.call.memory;
        const Word size = read32(m, address);
        std::vector<std::uint8_t> bytes(size, 0);
        auto put = [&](std::size_t at, auto value) { std::memcpy(bytes.data() + at, &value, sizeof value); };
        put(0, size);
        put(4, size == 156 ? (mask & pfm_all) : (mask & pfm_all2));
        put(8, p.numbering);
        put(10, p.effects);
        put(12, p.start);
        put(16, p.right);
        put(20, p.offset);
        put(24, p.alignment);
        put(26, std::uint16_t(p.tabs.size()));
        for (std::size_t i = 0; i < p.tabs.size() && i < 32; ++i) put(28 + 4 * i, p.tabs[i]);
        if (size == 188) {
            put(156, p.before);
            put(160, p.after);
            put(164, p.line);
            put(168, p.style);
            bytes[170] = p.rule;
            bytes[171] = p.outline;
            put(172, p.shading_weight);
            put(174, p.shading_style);
            put(176, p.numbering_start);
            put(178, p.numbering_style);
            put(180, p.numbering_tab);
            put(182, p.border_space);
            put(184, p.border_width);
            put(186, p.borders);
        }
        m.write(address, bytes.data(), bytes.size());
    }

    // Paragraph starts covering [a, b].
    std::vector<std::size_t> paragraphs(std::size_t a, std::size_t b) const {
        std::vector<std::size_t> starts;
        std::size_t p = doc.paragraph_start(a);
        for (;;) {
            starts.push_back(p);
            const auto e = doc.paragraph_end(p);
            if (e >= doc.size() || e >= b) break;
            p = e + doc.mark_length(e);
            if (p > b) break;
        }
        return starts;
    }

    Va set_para_format(Host& host, Va address) {
        const auto list = paragraphs(start(), end());
        auto change = doc.snapshot(doc.paragraph_start(start()), doc.size());
        for (auto p : list) {
            const auto e = doc.paragraph_end(p);
            const auto stop = e + doc.mark_length(e);
            auto f = read_para(host, address, doc.para_table[doc.para_at(p)]);
            if (!f) return 0;
            const auto index = doc.intern(f->first);
            for (std::size_t i = p; i < stop && i < doc.size(); ++i) doc.paras[i] = index;
            if (e >= doc.size()) doc.end_para = index;
        }
        remember(std::move(change), 0, false);
        changed();
        return 1;
    }

    Va get_para_format(Host& host, Va address) {
        if (!address) return 0;
        const Word size = read32(host.call.memory, address);
        if (size != 156 && size != 188) return 0;
        const auto list = paragraphs(start(), end());
        const auto& first = doc.para_table[doc.para_at(list.front())];
        Word mask = pfm_all2;
        for (auto p : list) {
            const auto& f = doc.para_table[doc.para_at(p)];
            if (f.start != first.start) mask &= ~pfm_startindent;
            if (f.right != first.right) mask &= ~pfm_rightindent;
            if (f.offset != first.offset) mask &= ~pfm_offset;
            if (f.alignment != first.alignment) mask &= ~pfm_alignment;
            if (f.tabs != first.tabs) mask &= ~pfm_tabstops;
            if (f.numbering != first.numbering) mask &= ~pfm_numbering;
            if (f.before != first.before) mask &= ~pfm_spacebefore;
            if (f.after != first.after) mask &= ~pfm_spaceafter;
            if (f.line != first.line || f.rule != first.rule) mask &= ~pfm_linespacing;
        }
        write_para(host, address, first, mask);
        return mask;
    }

    // ------------------------------------------------------------ streams

    std::u16string decode(std::string_view bytes, Word code_page) const {
        if (code_page == 1200) {
            std::u16string out(bytes.size() / 2, u'\0');
            std::memcpy(out.data(), bytes.data(), out.size() * 2);
            return out;
        }
        if (code_page == 1252 || code_page == 28591) {
            std::u16string out;
            for (char b : bytes) out.push_back(rtf::windows1252(static_cast<unsigned char>(b)));
            return out;
        }
        return acp::decode(std::string(bytes));
    }

    std::string encode(std::u16string_view text, Word code_page) const {
        if (code_page == 1200) {
            std::string out(text.size() * 2, '\0');
            std::memcpy(out.data(), text.data(), out.size());
            return out;
        }
        if (code_page == 1252 || code_page == 28591) {
            std::string out;
            for (auto c : text) {
                char byte = '?';
                if (c < 0x80 || (c >= 0xa0 && c < 0x100)) byte = char(c);
                else for (unsigned b = 0x80; b < 0xa0; ++b) if (rtf::windows1252(std::uint8_t(b)) == c) byte = char(b);
                out.push_back(byte);
            }
            return out;
        }
        return acp::encode(text);
    }

    // Inserts parsed RTF at the selection.
    void insert_rtf(const rtf::Parsed& parsed, bool whole) {
        const auto at = start(), count = end() - start();
        auto change = doc.replace(at, count, parsed.text, 0);
        for (std::size_t i = 0; i < parsed.text.size(); ++i) {
            doc.chars[at + i] = format_index(parsed.chars[i]);
            doc.paras[at + i] = doc.intern(parsed.paras[i]);
        }
        if (parsed.last_set && at + parsed.text.size() >= doc.size()) doc.end_para = doc.intern(parsed.last);
        else if (parsed.last_set) {
            // The trailing partial paragraph joins the paragraph it was inserted into.
            const auto index = doc.intern(parsed.last);
            const auto e = doc.paragraph_end(at + parsed.text.size());
            for (std::size_t i = doc.paragraph_start(at + parsed.text.size()); i <= e && i < doc.size(); ++i)
                doc.paras[i] = index;
        }
        if (whole) { undo.clear(); redo.clear(); }
        else remember(std::move(change), 0, false);
        anchor = caret = at + parsed.text.size();
        modified = true;
        changed();
    }

    Va stream_in(Host& host, Word flags, Va address) {
        if (!address) return 0;
        auto& m = host.call.memory;
        // richedit.h packs to 4 bytes: EDITSTREAM is {cookie@0, dwError@8, pfnCallback@12}.
        const Va cookie = m.read<Va>(address), callback = m.read<Va>(address + 12);
        m.write<Word>(address + 8, 0);
        if (!callback) return 0;
        constexpr Va chunk = 4096;
        const auto buffer = host.scratch(chunk + 16);
        std::string data;
        Word error = 0;
        for (;;) {
            m.write<std::int32_t>(buffer + chunk, 0);
            const std::array<Va, 4> args{cookie, buffer, chunk, buffer + chunk};
            error = Word(host.call.callback(callback, args));
            const auto read = m.read<std::int32_t>(buffer + chunk);
            if (read > 0) {
                std::string piece(std::size_t(std::min<Va>(Va(read), chunk)), '\0');
                m.read(buffer, piece.data(), piece.size());
                data += piece;
            }
            if (error || read <= 0) break;
            if (data.size() > (64u << 20)) break;
        }
        m.write<Word>(address + 8, error);
        const bool selection = flags & 0x8000;  // SFF_SELECTION
        const Word format = flags & 0xf;
        if (!selection) { anchor = 0; caret = doc.size(); }
        if (read_only() && selection) return 0;
        std::size_t count = 0;
        const bool rich = (format == 2 || format == 3) && rtf::detect(data);
        if (rich) {
            auto parsed = rtf::read(data, selection ? insertion_format() : default_format,
                                    doc.para_table[doc.para_at(start())]);
            if (!multiline()) {
                if (auto at = parsed.text.find(u'\r'); at != parsed.text.npos) {
                    parsed.text.resize(at);
                    parsed.chars.resize(at);
                    parsed.paras.resize(at);
                }
            }
            if (!selection) doc.clear();
            if (!selection) { anchor = caret = 0; }
            insert_rtf(parsed, !selection);
            count = parsed.text.size();
        } else if (format == 1 || format == 0x11 || !rich) {
            if ((format == 2 || format == 3) && !data.empty() && !rtf::detect(data)) {
                // Not RTF: nothing is read.
                after_change(host, false);
                return 0;
            }
            const Word code_page = (flags & 0x10) ? 1200 : (flags & 0x20) ? Word(flags >> 16) : 65001;
            const auto text = decode(data, code_page);
            if (!selection) {
                doc.clear();
                anchor = caret = 0;
                replace_selection(text, false, 0, false, &host, default_format);
            } else replace_selection(text, true, 0, false, &host);
            count = normalize(text).size();
            if (!selection) anchor = caret = 0;
        }
        if (!selection) { modified = false; anchor = caret = 0; }
        after_change(host, true);
        return count;
    }

    Va stream_out(Host& host, Word flags, Va address) {
        if (!address) return 0;
        auto& m = host.call.memory;
        // richedit.h packs to 4 bytes: EDITSTREAM is {cookie@0, dwError@8, pfnCallback@12}.
        const Va cookie = m.read<Va>(address), callback = m.read<Va>(address + 12);
        m.write<Word>(address + 8, 0);
        if (!callback) return 0;
        const bool selection = flags & 0x8000;
        const Word format = flags & 0xf;
        const auto a = selection ? start() : 0, b = selection ? end() : doc.size();
        std::string data;
        if (format == 2 || format == 3) data = rtf::write(doc, a, b, default_format);
        else {
            const Word code_page = (flags & 0x10) ? 1200 : (flags & 0x20) ? Word(flags >> 16) : 65001;
            data = encode(doc.range(a, b, true), code_page);
        }
        constexpr Va chunk = 4096;
        const auto buffer = host.scratch(chunk + 16);
        std::size_t sent = 0;
        Word error = 0;
        while (sent < data.size()) {
            const auto n = std::min<std::size_t>(chunk, data.size() - sent);
            m.write(buffer, data.data() + sent, n);
            m.write<std::int32_t>(buffer + chunk, 0);
            const std::array<Va, 4> args{cookie, buffer, Va(n), buffer + chunk};
            error = Word(host.call.callback(callback, args));
            const auto written = m.read<std::int32_t>(buffer + chunk);
            if (error || written <= 0) break;
            sent += std::size_t(written);
        }
        m.write<Word>(address + 8, error);
        return sent;
    }

    // ------------------------------------------------------------- input

    std::size_t word_left(std::size_t p) const {
        while (p > 0 && !Document::word_char(doc.text[p - 1])) --p;
        while (p > 0 && Document::word_char(doc.text[p - 1])) --p;
        return p;
    }
    std::size_t word_right(std::size_t p) const {
        while (p < doc.size() && Document::word_char(doc.text[p])) ++p;
        while (p < doc.size() && !Document::word_char(doc.text[p]) && doc.text[p] != u'\r') ++p;
        return p;
    }
    std::size_t step_back(std::size_t p) const {
        if (!p) return 0;
        if (p > 1 && acp::low(doc.text[p - 1]) && acp::high(doc.text[p - 2])) return p - 2;
        if (doc.crlf && p > 1 && doc.text[p - 1] == u'\n' && doc.text[p - 2] == u'\r') return p - 2;
        return p - 1;
    }
    std::size_t step_forward(std::size_t p) const {
        if (p >= doc.size()) return doc.size();
        if (p + 1 < doc.size() && acp::high(doc.text[p]) && acp::low(doc.text[p + 1])) return p + 2;
        if (doc.crlf && p + 1 < doc.size() && doc.text[p] == u'\r' && doc.text[p + 1] == u'\n') return p + 2;
        return p + 1;
    }

    void move_caret(Host& host, std::size_t to, bool extend) {
        caret = to;
        if (!extend) anchor = to;
        insertion.reset();
        grouping = false;
        show_caret(host);
    }

    bool key_down(Host& host, Word key, bool shift, bool control) {
        layout(host);
        switch (key) {
        case 0x25: // VK_LEFT
            if (!shift && start() != end()) move_caret(host, start(), false);
            else move_caret(host, control ? word_left(caret) : step_back(caret), shift);
            return true;
        case 0x27: // VK_RIGHT
            if (!shift && start() != end()) move_caret(host, end(), false);
            else move_caret(host, control ? word_right(caret) : step_forward(caret), shift);
            return true;
        case 0x26: case 0x28: { // VK_UP, VK_DOWN
            const auto line = line_of(caret);
            const auto target = key == 0x26 ? (line ? line - 1 : 0) : std::min(lines.size() - 1, line + 1);
            const auto [x, y] = point_of(host, caret);
            const auto r = text_rect(host);
            move_caret(host, position_at(host, x, r.top + lines[target].y - scroll_y), shift);
            return true;
        }
        case 0x24: // VK_HOME
            move_caret(host, control ? 0 : lines[line_of(caret)].start, shift);
            return true;
        case 0x23: // VK_END
            move_caret(host, control ? doc.size() : lines[line_of(caret)].end, shift);
            return true;
        case 0x21: case 0x22: { // VK_PRIOR, VK_NEXT
            const auto r = text_rect(host);
            const int page = std::max(1, r.bottom - r.top);
            const auto [x, y] = point_of(host, caret);
            scroll_y += key == 0x21 ? -page : page;
            clamp_scroll(host);
            move_caret(host, position_at(host, x, y), shift);
            return true;
        }
        case 0x2e: // VK_DELETE
            if (read_only()) return true;
            if (start() == end()) caret = control ? word_right(caret) : step_forward(caret);
            if (replace_selection(u"", true, 2, false, &host)) after_change(host, true);
            show_caret(host);
            return true;
        case 0x41: // Ctrl+A
            if (control) { anchor = 0; caret = doc.size(); needs_paint = true; return true; }
            return false;
        case 0x5a: // Ctrl+Z
            if (control) { undo_step(host); return true; }
            return false;
        case 0x59: // Ctrl+Y
            if (control) { redo_step(host); return true; }
            return false;
        default:
            return false;
        }
    }

    bool character(Host& host, char16_t ch) {
        if (read_only()) return false;
        if (ch == u'\b') {
            if (start() == end()) anchor = step_back(caret);
            if (replace_selection(u"", true, 2, false, &host)) after_change(host, true);
            show_caret(host);
            return true;
        }
        if (ch == u'\r' || ch == u'\n') {
            if (!multiline()) return false;
            if (replace_selection(u"\r", true, 1, true, &host)) after_change(host, true);
            show_caret(host);
            return true;
        }
        if (ch < 32 && ch != u'\t') return false;
        if (ch == u'\t' && !multiline()) return false;
        if (replace_selection(std::u16string_view(&ch, 1), true, 1, true, &host)) after_change(host, true);
        show_caret(host);
        return true;
    }

    bool undo_step(Host& host) {
        if (undo.empty()) return false;
        auto record = std::move(undo.back());
        undo.pop_back();
        auto inverse = doc.apply(record);
        inverse.anchor = anchor;
        inverse.caret = caret;
        redo.push_back(std::move(inverse));
        anchor = record.anchor;
        caret = record.caret;
        anchor = std::min(anchor, doc.size());
        caret = std::min(caret, doc.size());
        grouping = false;
        modified = true;
        changed();
        after_change(host, true);
        return true;
    }

    bool redo_step(Host& host) {
        if (redo.empty()) return false;
        auto record = std::move(redo.back());
        redo.pop_back();
        auto inverse = doc.apply(record);
        inverse.anchor = anchor;
        inverse.caret = caret;
        undo.push_back(std::move(inverse));
        anchor = caret = std::min(record.start + record.text.size(), doc.size());
        grouping = false;
        modified = true;
        changed();
        after_change(host, true);
        return true;
    }

    // ------------------------------------------------------------ messages

    std::optional<Va> message(Host& host, Word id, Va w, Va l) {
        style = host.style;
        auto& m = host.call.memory;
        switch (id) {
        case wm_create: return 0;
        case wm_erasebkgnd: return 1;
        case wm_paint: paint(host); return 0;
        case wm_size:
            layout_valid = false;
            needs_paint = true;
            clamp_scroll(host);
            return 0;
        case wm_getdlgcode: {
            Va code = 0x89 | 0x2000;  // DLGC_WANTCHARS | DLGC_HASSETSEL | DLGC_WANTARROWS | DLGC_WANTMESSAGE
            if (multiline()) code |= 4;  // DLGC_WANTALLKEYS
            return code;
        }
        case wm_setfocus:
            needs_paint = true;
            command(host, en_setfocus);
            return 0;
        case wm_killfocus:
            needs_paint = true;
            command(host, en_killfocus);
            return 0;
        case wm_enable: needs_paint = true; return 0;
        case wm_stylechanged: layout_valid = false; needs_paint = true; return {};
        case wm_settext: {
            if (!l) { set_text(u"", false); after_change(host, true); return 1; }
            const auto text = host.call.wide(l, 1u << 24);
            const auto bytes = acp::encode(text);
            if (!legacy && rtf::detect(bytes)) {
                anchor = 0;
                caret = doc.size();
                doc.clear();
                anchor = caret = 0;
                insert_rtf(rtf::read(bytes, default_format, ParaFormat{}), true);
                anchor = caret = 0;
            } else set_text(text, false);
            scroll_x = scroll_y = 0;
            after_change(host, true);
            return 1;
        }
        case wm_gettextlength: return doc.range(0, doc.size(), !legacy).size();
        case wm_gettext: return put_string(host, l, std::size_t(w), doc.range(0, doc.size(), !legacy), true);
        case wm_setfont: {
            font_handle = w;
            if (const auto* font = host.font ? host.font(w) : nullptr) {
                CharFormat f = default_format;
                f.face = std::u16string(gdi::family(*font));
                const int pixels = std::abs(font->attr.height);
                f.height = pixels ? pixels * twips_per_pixel : 200;
                f.weight = std::uint16_t(font->attr.weight ? font->attr.weight : 400);
                f.effects = (f.effects & ~(cfm_bold | cfm_italic | cfm_underline | cfm_strikeout)) |
                            (f.weight >= 551 ? cfm_bold : 0) | (font->attr.italic ? cfm_italic : 0) |
                            (font->attr.underline ? cfm_underline : 0) | (font->attr.strike ? cfm_strikeout : 0);
                f.charset = font->attr.charset;
                f.pitch = font->attr.pitch;
                default_format = f;
                for (auto& c : doc.chars) c = format_index(f);
                insertion.reset();
                changed();
            }
            return 0;
        }
        case wm_getfont: return font_handle;
        case wm_char: {
            if (filtered(host, id, w, l)) return 0;
            character(host, char16_t(w));
            return 0;
        }
        case wm_keydown: {
            if (filtered(host, id, w, l)) return 0;
            const bool shift = host.pressed && host.pressed(0x10), control = host.pressed && host.pressed(0x11);
            if (!key_down(host, Word(w), shift, control)) return {};
            after_change(host, false);
            return 0;
        }
        case wm_lbuttondown: case wm_lbuttondblclk: {
            if (filtered(host, id, w, l)) return 0;
            const int x = std::int16_t(l & 0xffff), y = std::int16_t((l >> 16) & 0xffff);
            const auto at = position_at(host, x, y);
            if (link_event(host, id, w, l, at)) return 0;
            if (host.focus) host.focus();
            if (id == wm_lbuttondblclk) {
                std::size_t a = at, b = at;
                while (a > 0 && Document::word_char(doc.text[a - 1])) --a;
                while (b < doc.size() && Document::word_char(doc.text[b])) ++b;
                anchor = a;
                caret = b;
            } else {
                caret = at;
                if (!(w & 4)) anchor = at;      // MK_SHIFT extends
                dragging = true;
                if (host.capture) host.capture(true);
            }
            insertion.reset();
            grouping = false;
            needs_paint = true;
            selection_changed(host);
            return 0;
        }
        case wm_mousemove: {
            if (filtered(host, id, w, l)) return 0;
            const int x = std::int16_t(l & 0xffff), y = std::int16_t((l >> 16) & 0xffff);
            const auto at = position_at(host, x, y);
            if (link_event(host, id, w, l, at)) return 0;
            if (dragging && at != caret) {
                caret = at;
                needs_paint = true;
                show_caret(host);
                selection_changed(host);
            }
            return 0;
        }
        case wm_lbuttonup: {
            const int x = std::int16_t(l & 0xffff), y = std::int16_t((l >> 16) & 0xffff);
            if (dragging) {
                dragging = false;
                if (host.capture) host.capture(false);
            }
            if (filtered(host, id, w, l)) return 0;
            link_event(host, id, w, l, position_at(host, x, y));
            return 0;
        }
        case wm_rbuttondown: case wm_rbuttonup:
            if (filtered(host, id, w, l)) return 0;
            return {};
        case wm_setcursor: return {};
        case wm_mousewheel: {
            const int delta = std::int16_t((w >> 16) & 0xffff);
            scroll_lines(host, -delta / 120 * 3);
            return 0;
        }
        case wm_vscroll: case wm_hscroll: {
            const int code = int(w & 0xffff);
            if (id == wm_vscroll) {
                const auto r = text_rect(host);
                const int page = std::max(1, r.bottom - r.top);
                if (code == 0) scroll_lines(host, -1);
                else if (code == 1) scroll_lines(host, 1);
                else if (code == 2) { scroll_y -= page; clamp_scroll(host); }
                else if (code == 3) { scroll_y += page; clamp_scroll(host); }
                else if (code == 4 || code == 5) { scroll_y = int((w >> 16) & 0xffff); clamp_scroll(host); }
                else if (code == 6) { scroll_y = 0; clamp_scroll(host); }
                else if (code == 7) { scroll_y = content_height; clamp_scroll(host); }
                if (event_mask & enm_scroll) command(host, en_vscroll);
            } else {
                if (code == 0) scroll_x = std::max(0, scroll_x - 8);
                else if (code == 1) scroll_x += 8;
                else if (code == 4 || code == 5) scroll_x = int((w >> 16) & 0xffff);
                clamp_scroll(host);
                if (event_mask & enm_scroll) command(host, en_hscroll);
            }
            needs_paint = true;
            return 0;
        }
        case wm_cut: case wm_clear:
            if (read_only()) return 0;
            if (replace_selection(u"", true, id == wm_cut ? 4 : 2, false, &host)) after_change(host, true);
            return 0;
        case wm_copy: case wm_paste: return 0;
        case wm_undo: case em_undo: return undo_step(host) ? 1 : 0;
        case em_redo: return redo_step(host) ? 1 : 0;
        case em_canundo: return !undo.empty();
        case em_canredo: return !redo.empty();
        case em_emptyundobuffer: undo.clear(); redo.clear(); grouping = false; return 0;
        case em_stopgrouptyping: grouping = false; return 0;
        case em_setundolimit: {
            undo_limit = std::size_t(w);
            while (undo.size() > undo_limit) undo.pop_front();
            if (!undo_limit) redo.clear();
            return undo_limit;
        }
        case em_getundoname: return undo.empty() ? 0 : Va(undo.back().kind);
        case em_getredoname: return redo.empty() ? 0 : Va(redo.back().kind);
        case em_getsel: {
            if (w) m.write<Word>(w, Word(start()));
            if (l) m.write<Word>(l, Word(end()));
            return start() > 0xffff || end() > 0xffff ? Va(-1) : Va(Word(start()) | (Word(end()) << 16));
        }
        case em_exgetsel:
            if (l) {
                const std::int32_t range[2]{std::int32_t(start()), std::int32_t(end())};
                m.write(l, range);
            }
            return 0;
        case em_setsel:
            select(long(std::int32_t(w)), long(std::int32_t(l)));
            show_caret(host);
            selection_changed(host);
            return end();
        case em_exsetsel: {
            if (!l) return end();
            const auto range = m.read<std::array<std::int32_t, 2>>(l);
            select(range[0], range[1]);
            show_caret(host);
            selection_changed(host);
            return end();
        }
        case em_hideselection: hide_selection = w != 0; needs_paint = true; return 0;
        case em_selectiontype: {
            const auto n = end() - start();
            return n == 0 ? 0 : n > 1 ? 1 | 4 : 1;   // SEL_TEXT | SEL_MULTICHAR
        }
        case em_replacesel: {
            if (read_only() && false) return 0;
            const auto text = l ? host.call.wide(l, 1u << 24) : std::u16string{};
            const auto bytes = acp::encode(text);
            if (!legacy && rtf::detect(bytes)) {
                insert_rtf(rtf::read(bytes, insertion_format(), doc.para_table[doc.para_at(start())]), false);
                after_change(host, true);
                return 1;
            }
            const bool done = replace_selection(text, w != 0, 0, false, &host);
            show_caret(host);
            after_change(host, done);
            return 1;
        }
        case em_gettextrange: {
            if (!l) return 0;
            const auto range = m.read<std::array<std::int32_t, 2>>(l);
            const Va buffer = m.read<Va>(l + 8);
            long a = range[0], b = range[1];
            if (b == -1 || b > long(doc.size())) b = long(doc.size());
            if (a < 0 || a > b) return 0;
            const auto text = doc.range(std::size_t(a), std::size_t(b));
            return put_string(host, buffer, text.size() * (unicode ? 1 : 4) + 1, text, unicode);
        }
        case em_getseltext: {
            const auto text = doc.range(start(), end());
            return put_string(host, l, text.size() * (unicode ? 1 : 4) + 1, text, unicode);
        }
        case em_gettextex: {
            if (!w || !l) return 0;
            const Word bytes = read32(m, w), flags = read32(m, w + 4), code_page = read32(m, w + 8);
            const bool selection = flags & 2, crlf = flags & 1;
            const auto text = selection ? doc.range(start(), end(), crlf) : doc.range(0, doc.size(), crlf);
            if (code_page == 1200) return put_string(host, l, bytes / 2, text, true);
            if (!bytes) return 0;
            auto encoded = encode(text, code_page == 0 ? 65001 : code_page);
            if (encoded.size() >= bytes) encoded.resize(bytes - 1);
            m.write(l, encoded.c_str(), encoded.size() + 1);
            return encoded.size();
        }
        case em_gettextlengthex: {
            if (!w) return Va(-2 & 0xffffffff);
            const Word flags = read32(m, w), code_page = read32(m, w + 4);
            if ((flags & 8) && (flags & 16)) return Va(0x80070057u);  // E_INVALIDARG
            const auto text = doc.range(0, doc.size(), (flags & 1) != 0);
            if ((flags & 16) || ((flags & 8) == 0 && code_page != 1200 && code_page != 0 && false))
                return encode(text, code_page == 1200 ? 1200 : 65001).size();
            return text.size();
        }
        case em_settextex: {
            if (!w) return 0;
            const Word flags = read32(m, w), code_page = read32(m, w + 4);
            std::u16string text;
            std::string bytes;
            if (l) {
                if (code_page == 1200) { text = host.call.wide(l, 1u << 24); bytes = acp::encode(text); }
                else { bytes = host.call.narrow(l, 1u << 26); text = decode(bytes, code_page ? code_page : 65001); }
            }
            const bool selection = flags & 2;
            if (!selection) { anchor = 0; caret = doc.size(); }
            if (rtf::detect(bytes)) {
                auto parsed = rtf::read(bytes, selection ? insertion_format() : default_format,
                                        doc.para_table[doc.para_at(start())]);
                if (!selection) { doc.clear(); anchor = caret = 0; }
                insert_rtf(parsed, !selection && !(flags & 1));
            } else if (!selection) {
                doc.clear();
                anchor = caret = 0;
                replace_selection(text, (flags & 1) != 0, 0, false, &host, default_format);
            } else replace_selection(text, (flags & 1) != 0, 0, false, &host);
            if (!selection) { anchor = caret = 0; modified = false; }
            after_change(host, true);
            return 1;
        }
        case em_getmodify: return modified;
        case em_setmodify: modified = w != 0; return 0;
        case em_setreadonly:
            host.style = w ? (host.style | es_readonly) : (host.style & ~es_readonly);
            style = host.style;
            options = w ? options | es_readonly : options & ~es_readonly;
            needs_paint = true;
            return 1;
        case em_setoptions: {
            const Word value = Word(l);
            switch (Word(w)) {
            case 1: options = value; break;          // ECOOP_SET
            case 2: options |= value; break;         // ECOOP_OR
            case 3: options &= value; break;         // ECOOP_AND
            case 4: options ^= value; break;         // ECOOP_XOR
            default: break;
            }
            host.style = (host.style & ~es_readonly) | (options & es_readonly);
            style = host.style;
            needs_paint = true;
            return options;
        }
        case em_getoptions: return options;
        case em_seteventmask: return std::exchange(event_mask, Word(l));
        case em_geteventmask: return event_mask;
        case em_exlimittext: case em_limittext: {
            std::size_t value = id == em_exlimittext ? std::size_t(l) : std::size_t(w);
            limit = value ? value : (id == em_exlimittext ? 32767 : 0x10000);
            if (id == em_limittext && !value) limit = 0x10000;
            return 0;
        }
        case em_getlimittext: return limit;
        case em_setbkgndcolor: {
            const Word previous = background;
            system_background = w != 0;
            background = system_background ? 0xffffff : Word(l) & 0xffffff;
            needs_paint = true;
            return previous;
        }
        case em_setcharformat: {
            const auto result = set_char_format(host, w, l);
            if (result) after_change(host, false);
            return result;
        }
        case em_getcharformat: return get_char_format(host, w, l);
        case em_setparaformat: return set_para_format(host, l);
        case em_getparaformat: return get_para_format(host, l);
        case em_streamin: {
            const auto count = stream_in(host, Word(w), l);
            show_caret(host);
            return count;
        }
        case em_streamout: return stream_out(host, Word(w), l);
        case em_findtext: case em_findtextw: case em_findtextex: case em_findtextexw: {
            if (!l) return Va(-1);
            const bool wide = id == em_findtextw || id == em_findtextexw || unicode;
            const auto range = m.read<std::array<std::int32_t, 2>>(l);
            const auto needle = guest_string(host, m.read<Va>(l + 8), wide);
            std::size_t found_end = 0;
            // RichEdit 1.0 always searches forward.
            const Word flags = legacy ? (Word(w) | 1) : Word(w);
            const long at = doc.find(needle, range[0], range[1], flags, found_end);
            if (id == em_findtextex || id == em_findtextexw) {
                const std::int32_t found[2]{std::int32_t(at), std::int32_t(at < 0 ? -1 : long(found_end))};
                m.write(l + 16, found);
            }
            return Va(std::int64_t(at));
        }
        case em_findwordbreak: {
            const auto p = std::min<std::size_t>(std::size_t(l), doc.size());
            switch (Word(w)) {
            case 0: case 6: return word_left(p);              // WB_LEFT, WB_LEFTBREAK
            case 1: case 7: {                                 // WB_RIGHT, WB_RIGHTBREAK
                std::size_t q = p;
                while (q < doc.size() && Document::word_char(doc.text[q])) ++q;
                return q;
            }
            case 4: return word_left(p);                      // WB_MOVEWORDLEFT
            case 5: return word_right(p);                     // WB_MOVEWORDRIGHT
            case 2: return p < doc.size() && !Document::word_char(doc.text[p]); // WB_ISDELIMITER
            case 3: return p < doc.size() && doc.text[p] == u' ' ? 1 : 0;       // WB_CLASSIFY (WBF_ISWHITE)
            default: return 0;
            }
        }
        case em_setwordbreakprocex: return 0;
        case em_getwordbreakprocex: return 0;
        case em_autourldetect: {
            if (w > 15) return Va(0x80070057u);
            auto_url = w != 0;
            if (!auto_url) {
                for (std::size_t i = 0; i < doc.size(); ++i)
                    if (char_at(i).effects & cfm_link) {
                        auto f = char_at(i);
                        f.effects &= ~cfm_link;
                        doc.chars[i] = format_index(f);
                    }
            }
            changed();
            return 0;
        }
        case em_getautourldetect: return auto_url;
        case em_settextmode: {
            if (doc.size()) return Va(0x80070057u) & 0;  // only an empty control changes mode
            const Word mode = Word(w);
            if (mode & 1) text_mode = (text_mode & ~3u) | 1;
            if (mode & 2) text_mode = (text_mode & ~3u) | 2;
            if (mode & 4) text_mode = (text_mode & ~12u) | 4;
            if (mode & 8) text_mode = (text_mode & ~12u) | 8;
            if (mode & 16) text_mode = (text_mode & ~48u) | 16;
            if (mode & 32) text_mode = (text_mode & ~48u) | 32;
            return 0;
        }
        case em_gettextmode: return text_mode;
        case em_settargetdevice:
            wrap = l != 1;
            layout_valid = false;
            needs_paint = true;
            return 1;
        case em_setolecallback: ole_callback = l; return 1;
        case em_getoleinterface: if (l) m.write<Va>(l, 0); return 0;
        case em_canpaste: return 0;
        case em_pastespecial: return 0;
        case em_requestresize: request_resize(host); return 0;
        case em_showscrollbar: return 0;
        case em_setwordwrapmode: case em_getwordwrapmode: return 0;
        case em_setpunctuation: punctuation = Word(w); return 1;
        case em_getpunctuation: return punctuation;
        case em_setimecolor: case em_getimecolor: return 1;
        case em_setimeoptions: ime_options = Word(l); return 1;
        case em_getimeoptions: return ime_options;
        case em_getimecompmode: return 0;
        case em_setlangoptions: lang_options = Word(l); return 1;
        case em_getlangoptions: return lang_options;
        case em_settypographyoptions: typography = (typography & ~Word(l)) | (Word(w) & Word(l)); return 1;
        case em_gettypographyoptions: return typography;
        case em_seteditstyle: edit_style = (edit_style & ~Word(l)) | (Word(w) & Word(l)); return edit_style;
        case em_geteditstyle: return edit_style;
        case em_getzoom:
            if (w) m.write<Word>(w, zoom_numerator);
            if (l) m.write<Word>(l, zoom_denominator);
            return 1;
        case em_setzoom: {
            if ((w == 0) != (l == 0) || (w && (w > 64 * l || w * 64 < l))) return 0;
            zoom_numerator = Word(w);
            zoom_denominator = Word(l);
            return 1;
        }
        case em_setfontsize: {
            const int delta = int(std::int32_t(w));
            if (start() == end() || read_only()) return delta ? 1 : 0;
            auto change = doc.snapshot(start(), end());
            for (std::size_t i = start(); i < end(); ++i) {
                auto f = char_at(i);
                f.height = std::clamp(f.height + delta * 20, 20, 1638 * 20);
                doc.chars[i] = format_index(f);
            }
            remember(std::move(change), 0, false);
            changed();
            return 1;
        }
        case em_getlinecount: layout(host); return lines.size();
        case em_lineindex: {
            layout(host);
            long line = long(std::int32_t(w));
            if (line < 0) line = long(line_of(caret));
            if (line >= long(lines.size())) return Va(-1);
            return lines[std::size_t(line)].start;
        }
        case em_linelength: {
            layout(host);
            long p = long(std::int32_t(w));
            if (p < 0) {
                if (start() == end()) return 0;
                const auto& a = lines[line_of(start())];
                const auto& b = lines[line_of(end())];
                return (start() - a.start) + (b.end - std::min(end(), b.end));
            }
            if (p > long(doc.size())) return 0;
            const auto& line = lines[line_of(std::size_t(p))];
            return line.end - line.start;
        }
        case em_linefromchar: case em_exlinefromchar: {
            layout(host);
            long p = long(std::int32_t(id == em_exlinefromchar ? l : w));
            if (p < 0) p = long(start());
            return line_of(std::min<std::size_t>(std::size_t(p), doc.size()));
        }
        case em_getline: {
            layout(host);
            if (!l || w >= lines.size()) return 0;
            const auto count = m.read<std::uint16_t>(l);
            const auto& line = lines[std::size_t(w)];
            auto text = doc.range(line.start, line.next);
            if (!legacy && !text.empty() && text.back() == u'\r') text += u"\n";
            if (unicode) {
                const auto n = std::min<std::size_t>(count, text.size());
                if (n) m.write(l, text.data(), n * 2);
                if (n < count) m.write<char16_t>(l + n * 2, 0);
                return n;
            }
            auto bytes = acp::encode(text);
            const auto n = std::min<std::size_t>(count, bytes.size());
            if (n) m.write(l, bytes.data(), n);
            if (n < count) m.write<char>(l + n, 0);
            return n;
        }
        case em_getfirstvisibleline: layout(host); return first_visible_line();
        case em_linescroll: {
            layout(host);
            scroll_x = std::max(0, scroll_x + int(std::int32_t(w)) * 8);
            if (multiline()) scroll_lines(host, int(std::int32_t(l)));
            else clamp_scroll(host);
            needs_paint = true;
            return multiline() ? 1 : 0;
        }
        case em_scroll: {
            layout(host);
            const int before = first_visible_line();
            const auto r = text_rect(host);
            const int page = std::max(1, r.bottom - r.top);
            switch (Word(w)) {
            case 0: scroll_lines(host, -1); break;
            case 1: scroll_lines(host, 1); break;
            case 2: scroll_y -= page; clamp_scroll(host); break;
            case 3: scroll_y += page; clamp_scroll(host); break;
            default: return 0;
            }
            needs_paint = true;
            const int moved = first_visible_line() - before;
            return Va(Word(std::uint16_t(std::int16_t(moved)))) | (Va(1) << 16);
        }
        case em_scrollcaret: show_caret(host); return 0;
        case em_getscrollpos:
            if (l) { const std::int32_t p[2]{scroll_x, scroll_y}; m.write(l, p); }
            return 1;
        case em_setscrollpos:
            if (l) {
                layout(host);
                const auto p = m.read<std::array<std::int32_t, 2>>(l);
                scroll_x = std::max(0, int(p[0]));
                scroll_y = std::max(0, int(p[1]));
                clamp_scroll(host);
                needs_paint = true;
            }
            return 1;
        case em_getthumb: return scroll_y;
        case em_posfromchar: {
            if (w > 0xffff) {
                // POINTL* in wParam, the character index in lParam.
                const auto p = std::size_t(std::max<std::int64_t>(0, std::int32_t(l)));
                if (p > doc.size()) return 0;
                const auto [x, y] = point_of(host, p);
                const std::int32_t point[2]{x, y};
                m.write(w, point);
                return 0;
            }
            const auto p = std::size_t(w);
            if (p > doc.size()) return Va(-1);
            const auto [x, y] = point_of(host, p);
            return Va(Word(std::uint16_t(x)) | (Word(std::uint16_t(y)) << 16));
        }
        case em_charfrompos: {
            if (!l) return 0;
            const auto p = m.read<std::array<std::int32_t, 2>>(l);
            return position_at(host, p[0], p[1]);
        }
        case em_getrect: {
            if (!l) return 0;
            const auto r = text_rect(host);
            const std::int32_t rect[4]{r.left, r.top, r.right, r.bottom};
            m.write(l, rect);
            return 0;
        }
        case em_setrect: case em_setrectnp: {
            if (!l) { rect_set = false; }
            else {
                const auto r = m.read<std::array<std::int32_t, 4>>(l);
                const bool relative = w != 0;
                format_rect = {r[0], r[1], r[2], r[3]};
                if (relative) {
                    const auto base = text_rect(host);
                    format_rect = {base.left + r[0], base.top + r[1], base.right + r[2], base.bottom + r[3]};
                }
                rect_set = true;
            }
            layout_valid = false;
            needs_paint = true;
            return 0;
        }
        case em_setmargins: {
            if (w & 1) margin_left = (w & 0xffff0000) == 0xffff0000 ? 1 : int(l & 0xffff);
            if (w & 2) margin_right = int((l >> 16) & 0xffff);
            layout_valid = false;
            needs_paint = true;
            return 0;
        }
        case em_getmargins: return Va(Word(margin_left) | (Word(margin_right) << 16));
        case em_setpasswordchar: password = char16_t(w); layout_valid = false; needs_paint = true; return 0;
        case em_getpasswordchar: return password;
        case em_settabstops: return 1;
        case em_formatrange: case em_displayband: return l ? Va(doc.size()) : 0;
        default: return {};
        }
    }

    void scroll_lines(Host& host, int count) {
        layout(host);
        if (lines.empty() || !count) return;
        int index = std::clamp(first_visible_line() + count, 0, int(lines.size()) - 1);
        scroll_y = lines[std::size_t(index)].y;
        clamp_scroll(host);
        needs_paint = true;
    }
};

Control::Control(std::uint32_t atom, std::uint32_t style, std::u16string_view title)
    : impl_(std::make_unique<Impl>(atom, style, title)) {}
Control::~Control() = default;

std::optional<Va> Control::message(Host& host, std::uint32_t id, Va w, Va l) {
    return impl_->message(host, id, w, l);
}

void Control::paint(Host& host) { impl_->paint(host); }
bool Control::dirty() const { return impl_->needs_paint; }

std::uint32_t library_classes(std::string_view library) {
    if (library == "riched20.dll") return 0x10000;
    if (library == "msftedit.dll") return 0x20000 | 0x10000;
    if (library == "riched32.dll") return 0x40000 | 0x10000;
    return 0;
}

bool supports(std::string_view name) {
    return name == "CreateTextServices" || name == "ShutdownTextServices" || name == "REExtendedRegisterClass" ||
           name == "RichEditANSIWndProc" || name == "RichEdit10ANSIWndProc";
}

std::string_view owner(std::string_view name) {
    return name == "RichEditANSIWndProc" || name == "RichEdit10ANSIWndProc" || name == "REExtendedRegisterClass"
               ? "riched20.dll" : "riched20.dll";
}

std::optional<Va> dispatch(std::string_view name, Call& c) {
    if (name == "CreateTextServices") {
        // Windowless text services (ITextServices) are not implemented.
        if (c.arg(2)) c.memory.write<Va>(c.arg(2), 0);
        return 0x80004001u;  // E_NOTIMPL
    }
    if (name == "ShutdownTextServices") return 0;
    if (name == "REExtendedRegisterClass") return 0;
    if (name == "RichEditANSIWndProc" || name == "RichEdit10ANSIWndProc") return 0;
    return {};
}

} // namespace transmute::win64::richedit
