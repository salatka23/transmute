#pragma once

// The RichEdit control itself: selection, editing, undo, layout, painting,
// notifications and messages over the Document model. Internal to the
// richedit*.cpp files; USER32 sees richedit.hpp only.

#include "win64/gui/message_acp.hpp"
#include "win64/gui/richedit.hpp"
#include "win64/gui/richedit_com.hpp"
#include "win64/gui/richedit_model.hpp"
#include "win64/gui/richedit_rtf.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace transmute::win64::richedit {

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
    wm_enable = 0x0a, wm_stylechanged = 0x7d, wm_destroy = 2, wm_ncdestroy = 0x82, wm_keyup = 0x101,
    wm_rbuttondblclk = 0x206, em_setwordbreakproc = 0xd0, em_getwordbreakproc = 0xd1,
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
    es_autohscroll = 0x80, es_nohidesel = 0x100, es_readonly = 0x800, es_wantreturn = 0x1000, es_disablenoscroll = 0x2000,
    es_selectionbar = 0x01000000, ws_hscroll = 0x100000, ws_vscroll = 0x200000, ws_disabled = 0x08000000,
    ws_visible = 0x10000000,
    es_savesel = 0x8000, es_vertical = 0x400000,
    // The styles that EM_SETOPTIONS sets.
    option_styles = es_autovscroll | es_autohscroll | es_nohidesel | es_readonly | es_wantreturn | es_savesel |
                    es_selectionbar | es_vertical,
};

constexpr int twips_per_pixel = 15;           // 1440 twips per inch at 96 DPI

inline bool monospace(const CharFormat& f) {
    std::u16string name;
    for (auto c : f.face) name.push_back(c >= u'A' && c <= u'Z' ? char16_t(c + 32) : c);
    return (f.pitch & 3) == 1 || name == u"courier new" || name == u"consolas" || name == u"courier" ||
           name == u"lucida console" || name == u"fixedsys" || name == u"terminal" || name == u"monospace";
}

inline offscreen::Style style_of(const CharFormat& f) {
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

struct Run {
    std::size_t start, end;
    offscreen::Style style;
    Color ink, back;
    bool back_set;
    int rise;
    int object_height{};                      // of an embedded object, or 0
};

struct Line {
    std::size_t start{}, end{};               // text range, excluding the paragraph mark
    std::size_t next{};                       // the first position of the next line
    std::u16string label{};                   // the bullet or number of its paragraph
    int label_x{};
    offscreen::Style label_style{};
    int y{}, height{}, ascent{}, left{};
    std::vector<int> x;                       // boundaries, x[i] is the left of start+i
    std::vector<Run> runs;
};

inline Word read32(Memory& m, Va a) { return m.read<Word>(a); }

struct Control::Impl : std::enable_shared_from_this<Control::Impl> {
    Document doc;
    bool legacy{}, unicode{true}, version5{};  // version5: msftedit.dll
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
    // ITextDocument::Undo can suspend recording (the stacks stay) or turn
    // undo off altogether.
    enum class Undo { on, suspended, off };
    Undo undo_mode{Undo::on};
    bool grouping{};                          // the last undo record accepts typing
    Word text_mode{2 | 8 | 32};               // TM_RICHTEXT | TM_MULTILEVELUNDO | TM_MULTICODEPAGE
    Word edit_style{}, lang_options{}, typography{}, punctuation{}, ime_options{};
    Word zoom_numerator{}, zoom_denominator{};
    bool wrap{true};
    ParaFormat default_para;                  // from ES_CENTER and ES_RIGHT
    Va word_break{};                          // EDITWORDBREAKPROC
    // IsDialogMessage asked for this control's keys, which then go to the
    // window that was the parent at creation.
    bool dialog_mode{};
    Va dialog{};
    std::pair<int, int> client_size{};
    Va ole_callback{};                        // IRichEditOleCallback, referenced
    // An embedded object behind a U+FFFC. Its character's format carries
    // the key, so edits and undo records move it without extra bookkeeping.
    struct Embedded {
        Guid clsid{};
        Va object{}, storage{}, site{};       // referenced interfaces
        int width{}, height{};                // HIMETRIC
        Word aspect{1}, flags{}, user{};
    };
    std::map<Word, Embedded> objects;
    Word next_object{1};
    // Set when the text or an undo record that may hold objects changed.
    bool objects_changed{};
    Enter enter;
    bool detached{};                          // the window or host is gone
    int frozen{};                             // ITextDocument::Freeze
    Va com_object{}, com_selection{};         // referenced: IRichEditOle, ITextSelection
    std::u16string file_name;                 // ITextDocument::Open and Save
    Va file{};
    float default_tab{36};                    // points
    int edit_group{}, edit_depth{}, next_group{};
    Rect format_rect{};
    bool rect_set{};
    int margin_left{1}, margin_right{1}, margin_top{};
    bool transparent{};                       // TXTBACK_TRANSPARENT
    Word bars{};                              // WS_VSCROLL and WS_HSCROLL as created
    std::array<bool, 2> bar_needed{};
    bool caret_shown{};                       // by the ITextHost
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
        version5 = atom == 0x9e;
        style = window_style;
        bars = style & (ws_vscroll | ws_hscroll);
        doc.crlf = legacy;
        if (legacy) limit = 32767;
        else limit = 32767;
        options = window_style & option_styles;
        wrap = !(style & (legacy ? es_autohscroll : ws_hscroll | es_autohscroll));
        if (style & es_center) default_para.alignment = 3;
        else if (style & es_right) default_para.alignment = 2;
        doc.end_para = doc.intern(default_para);
        if (window_style & ws_vscroll) options |= es_autovscroll;
        if ((window_style & ws_hscroll) && !legacy) options |= es_autohscroll;
        if (!title.empty()) set_text(title, false);
        last_selection = {0, 0};
    }

    // ------------------------------------------------------------ formats

    std::uint16_t format_index(const CharFormat& f) { return doc.intern(f); }
    // The final paragraph mark, behind the text, has a format too.
    const CharFormat& char_at(std::size_t p) const {
        return doc.char_table[p < doc.chars.size() ? doc.chars[p] : doc.end_char];
    }

    CharFormat insertion_format() const {
        auto f = neighbour_format();
        f.object = 0;
        return f;
    }

    CharFormat neighbour_format() const {
        if (insertion) return *insertion;
        const auto at = start();
        if (doc.text.empty()) return char_at(0);
        // The format of the preceding character continues, except at the
        // start of a paragraph, which takes the following one.
        if (at > 0 && doc.text[at - 1] != u'\r') return char_at(at - 1);
        if (at < doc.text.size()) return char_at(at);
        return char_at(at - 1);
    }

    // RichEdit 2.0 and later end every rich-text story with a paragraph
    // mark that is not part of the text. Selections may include it, so
    // anchor and caret range up to story_end(); start(), end() and
    // position() are the same positions within the text.
    // The final mark of RichEdit 1.0 is a CR LF pair.
    std::size_t story_end() const { return doc.size() + (legacy ? 2 : text_mode & 1 ? 0 : 1); }
    std::size_t selection_start() const { return std::min(anchor, caret); }
    std::size_t selection_end() const { return std::max(anchor, caret); }
    std::size_t start() const { return std::min(selection_start(), doc.size()); }
    std::size_t end() const { return std::min(selection_end(), doc.size()); }
    std::size_t position() const { return std::min(caret, doc.size()); }
    bool read_only() const { return options & es_readonly; }
    bool multiline() const { return style & es_multiline; }

    // ------------------------------------------------------------- editing

    void remember(Change change, int kind, bool typing) {
        change.kind = kind;
        change.typing = typing;
        change.anchor = anchor;
        change.caret = caret;
        change.group = edit_group;
        if (undo_mode != Undo::on || !undo_limit) return;
        redo.clear();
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
            // RichEdit 1.0 does not convert line ends.
            if (legacy) { out.push_back(c); continue; }
            // CR CR LF is a soft line break of an edit control.
            if (text.substr(i, 3) == u"\r\r\n") { out.push_back(u' '); i += 2; }
            else if (c == u'\r' && i + 1 < text.size() && text[i + 1] == u'\n') { out.push_back(u'\r'); ++i; }
            else if (c == u'\n') out.push_back(u'\r');
            else out.push_back(c);
        }
        if (!multiline()) {
            // A single-line control keeps the text before the first break.
            if (auto at = out.find_first_of(u"\r\n"); at != out.npos) out.resize(at);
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
        const bool everything = text.empty() && count == doc.size() && selection_end() > doc.size();
        auto change = doc.replace(at, count, text, format_index(f));
        // Without its last paragraph mark the text starts over.
        if (everything) doc.end_para = doc.intern(default_para);
        if (undoable) remember(std::move(change), kind, typing);
        else { undo.clear(); redo.clear(); grouping = false; }
        anchor = caret = at + text.size();
        insertion.reset();
        modified = true;
        changed();
        if (truncated && host) command(*host, en_maxtext);
        return true;
    }

    // Replaces [from, to) and leaves the selection where it was, moved with
    // the text around it.
    bool edit_range(Host& host, std::size_t from, std::size_t to, std::u16string_view raw, int kind,
                    std::optional<CharFormat> format = {}) {
        Span kept{anchor, caret};
        const auto last = story_end();
        const bool to_end = kept.start == last || kept.end == last;
        doc.spans.push_back(&kept);
        anchor = from;
        caret = to;
        const bool done = replace_selection(raw, true, kind, false, &host, std::move(format));
        std::erase(doc.spans, &kept);
        anchor = to_end && kept.start >= doc.size() ? std::min(kept.start, story_end()) : kept.start;
        caret = std::min(kept.end, story_end());
        return done;
    }

    // Changes the format of every character in [from, to).
    void format_range(std::size_t from, std::size_t to, const std::function<void(CharFormat&)>& change) {
        to = std::min(to, doc.size());
        if (from >= to) return;
        auto record = doc.snapshot(from, to);
        for (auto i = from; i < to; ++i) {
            auto f = char_at(i);
            change(f);
            doc.chars[i] = format_index(f);
        }
        remember(std::move(record), 0, false);
        modified = true;
        changed();
    }

    void format_paragraphs(std::size_t from, std::size_t to, const std::function<void(ParaFormat&)>& change) {
        const auto list = paragraphs(std::min(from, doc.size()), std::min(to, doc.size()));
        auto record = doc.snapshot(list.front(), doc.size());
        for (auto p : list) {
            auto f = doc.para_table[doc.para_at(p)];
            change(f);
            const auto index = doc.intern(f);
            const auto e = doc.paragraph_end(p);
            for (auto i = p; i < e + doc.mark_length(e); ++i) doc.paras[i] = index;
            if (e >= doc.size()) doc.end_para = index;
        }
        remember(std::move(record), 0, false);
        modified = true;
        changed();
    }

    void set_text(std::u16string_view raw, bool keep_undo) {
        anchor = 0;
        caret = doc.size();
        insertion.reset();
        // A program may exceed the limit, which then grows with the text.
        const auto kept = std::exchange(limit, std::string::npos);
        replace_selection(raw, keep_undo, 0, false, nullptr, CharFormat(char_at(doc.size())));
        limit = std::max(kept, doc.size());
        anchor = caret = 0;
        modified = false;
    }

    void changed() {
        layout_valid = false;
        needs_paint = true;
        if (!objects.empty()) objects_changed = true;
        if (auto_url) detect_urls();
    }

    // EM_AUTOURLDETECT: URLs carry the link effect while detection is on.
    void detect_urls() {
        static constexpr std::u16string_view schemes[]{
            u"http:", u"https:", u"ftp:", u"file:", u"mailto:", u"news:", u"gopher:", u"telnet:",
            u"nntp:", u"prospero:", u"wais:", u"notes:", u"www."};
        const auto& t = doc.text;
        std::vector<bool> link(t.size(), false);
        auto space = [](char16_t ch) { return ch <= u' ' || ch == 0xa0 || ch == 0x2028 || ch == 0x3000; };
        // Punctuation that belongs to a URL only with more of it behind.
        auto neutral = [](char16_t ch) { return std::u16string_view(u"-![]{}()\";:'?<>.,").find(ch) != std::u16string_view::npos; };
        // A URL starts after a space or neutral punctuation.
        auto boundary = [&](std::size_t i) { return i == 0 || space(t[i - 1]) || neutral(t[i - 1]); };
        for (std::size_t i = 0; i < t.size(); ++i) {
            if (!boundary(i)) continue;
            for (auto s : schemes) {
                if (i + s.size() >= t.size()) continue;
                bool match = true;
                for (std::size_t k = 0; k < s.size() && match; ++k)
                    match = Document::fold(t[i + k]) == s[k];
                if (!match) continue;
                std::size_t e = i + s.size();
                while (e < t.size() && !space(t[e])) ++e;
                while (e > i + s.size() && neutral(t[e - 1])) --e;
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
        const long size = long(doc.size()), last = long(story_end());
        const std::pair before{anchor, caret};
        place_selection(from, to, size, last);
        // Setting the same empty selection keeps its insertion format.
        if (before != std::pair{anchor, caret} || anchor != caret) insertion.reset();
        grouping = false;
    }
    void place_selection(long from, long to, long size, long last) {
        if (from < 0) { anchor = caret = to < 0 ? std::size_t(size) : end(); return; }
        if (to < 0 || to > last) to = last;
        from = std::min(from, last);
        if (legacy) {
            if (from == size + 1) from = size;
            if (to == size + 1) to = size;
        }
        if (from == to) from = to = std::min(from, size);
        anchor = std::size_t(from);
        caret = std::size_t(to);
        if (legacy) {
            // A selection end never splits a CR LF pair.
            auto fix = [&](std::size_t& p) { if (p > 0 && p < doc.size() && doc.text[p] == u'\n' && doc.text[p - 1] == u'\r') ++p; };
            fix(anchor);
            fix(caret);
        }
    }

    // ------------------------------------------------------------- layout

    Rect text_rect(const Host& host) const {
        if (rect_set) return format_rect;
        Rect r = host.area;
        r.left += margin_left;
        r.right -= margin_right;
        r.top += margin_top + (host.client_edge ? 1 : 0);
        return r;
    }

    // Twips to pixels at the current zoom.
    int px(int twips) const {
        if (zoom_denominator) return int(std::int64_t(twips) * zoom_numerator / (std::int64_t(twips_per_pixel) * zoom_denominator));
        return twips / twips_per_pixel;
    }
    offscreen::Style styled(const CharFormat& f) const {
        if (!zoom_denominator) return style_of(f);
        auto scaled = f;
        scaled.height = std::max(1, int(std::int64_t(f.height) * zoom_numerator / zoom_denominator));
        return style_of(scaled);
    }
    int tab_width() const { return std::max(1, px(int(default_tab * 20))); }

    // The bullet or number in front of a paragraph (PARAFORMAT2 wNumbering
    // and wNumberingStyle); `index` counts from 0 within its list.
    static std::u16string label_of(const ParaFormat& p, int index) {
        if (!p.numbering) return {};
        if (p.numbering == 1) return u"\u2022";
        const int value = std::max<int>(p.numbering_start, 0) + index;
        std::u16string digits;
        auto decimal = [&] { for (char ch : std::to_string(value)) digits.push_back(char16_t(ch)); };
        if ((p.numbering == 3 || p.numbering == 4) && value > 0) {
            for (int n = value; n > 0; n = (n - 1) / 26)
                digits.insert(digits.begin(), char16_t((p.numbering == 3 ? u'a' : u'A') + (n - 1) % 26));
        } else if ((p.numbering == 5 || p.numbering == 6) && value > 0 && value < 4000) {
            static constexpr std::pair<int, std::u16string_view> roman[]{
                {1000, u"m"}, {900, u"cm"}, {500, u"d"}, {400, u"cd"}, {100, u"c"}, {90, u"xc"}, {50, u"l"},
                {40, u"xl"}, {10, u"x"}, {9, u"ix"}, {5, u"v"}, {4, u"iv"}, {1, u"i"}};
            int n = value;
            for (const auto& [unit, text] : roman) for (; n >= unit; n -= unit) digits += text;
            if (p.numbering == 6) for (auto& ch : digits) ch = char16_t(ch - 32);
        } else decimal();
        switch (p.numbering_style & 0xf00) {
        case 0: return digits + u")";
        case 0x100: return u"(" + digits + u")";
        case 0x200: return digits + u".";
        case 0x400: return {};
        default: return digits;
        }
    }

    // HIMETRIC to pixels at 96 DPI, rounded as MulDiv does.
    static int pixels(int himetric) { return int((std::int64_t(himetric) * 96 + 1270) / 2540); }

    void layout(Host& host) {
        const auto r = text_rect(host);
        const int width = std::max(1, r.right - r.left);
        if (layout_valid && layout_width == width) return;
        layout_width = width;
        layout_valid = true;
        lines.clear();
        const bool wrapping = wrap && multiline();
        int number = 0;
        const ParaFormat* previous_para = nullptr;
        int y = 0;
        content_width = 0;
        std::size_t p = 0;
        const auto& text = doc.text;
        for (;;) {
            const auto para_end = doc.paragraph_end(p);
            const auto mark = doc.mark_length(para_end);
            const auto& pf = doc.para_table[doc.para_at(p)];
            number = pf.numbering && previous_para && previous_para->numbering == pf.numbering ? number + 1 : 0;
            previous_para = &pf;
            const auto label = label_of(pf, number);
            // The text of a numbered line starts at its tab.
            const int hang = pf.numbering ? std::max<int>(pf.numbering_tab, pf.offset) : 0;
            const int first_indent = std::max(0, px(pf.start + hang));
            const int rest_indent = std::max(0, px(pf.start + pf.offset));
            const int right_indent = px(pf.right);
            y += px(pf.before);
            // Measure the paragraph run by run.
            std::vector<int> advance;          // per position advance
            std::vector<Run> runs;
            std::size_t i = p;
            while (i < para_end) {
                std::size_t j = i;
                const auto format = doc.chars[i];
                const auto& f = doc.char_table[format];
                while (j < para_end && doc.chars[j] == format && text[j] != u'\t' && !f.object) ++j;
                if (j == i) j = i + 1;         // a tab or an object on its own
                Run run{i, j, styled(f), (f.effects & cfe_autocolor) ? 0u : f.color,
                        (f.effects & cfe_autobackcolor) ? 0u : f.back, !(f.effects & cfe_autobackcolor),
                        px(f.offset)};
                if ((f.effects & cfm_link) && (f.effects & cfe_autocolor)) run.ink = 0xcc6600;
                if (text[i] == u'\t') advance.push_back(0);
                else if (auto it = objects.find(f.object); f.object && it != objects.end()) {
                    advance.push_back(pixels(it->second.width));
                    run.object_height = std::max(1, pixels(it->second.height));
                }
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
            const auto mark_format = para_end < text.size() ? char_at(para_end)
                                      : (text.empty() ? insertion_format() : char_at(text.size() - 1));
            const auto mark_metrics = offscreen::metrics(styled(mark_format));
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
                            const int tx = px(t) - indent;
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
                if (first && !label.empty()) {
                    line.label = label;
                    line.label_x = px(pf.start) - first_indent;
                    line.label_style = styled(mark_format);
                    line.label_style.underline = false;
                }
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
                    ascent = std::max(ascent, std::max(run.object_height, m.ascent) + std::max(0, run.rise));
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
                if (pf.rule == 4 && pf.line) line.height = std::max(line.height, px(pf.line));
                if (pf.rule == 3 && pf.line) line.height = px(std::abs(pf.line));
                if (pf.rule == 1) line.height = line.height * 3 / 2;
                if (pf.rule == 2) line.height *= 2;
                line.y = y;
                const int used = pos;
                line.left = indent;
                if (pf.alignment == 2) line.left = std::max(indent, available + indent - used);
                else if (pf.alignment == 3) line.left = indent + std::max(0, (available - used) / 2);
                content_width = std::max(content_width, line.left + used);
                y += line.height;
                const bool last_of_paragraph = line_end >= para_end;
                if (last_of_paragraph) line.next = para_end + mark;
                lines.push_back(std::move(line));
                line_start = line_end;
                first = false;
                if (!multiline()) break;
            } while (line_start < para_end);
            y += px(pf.after);
            if (!multiline() || para_end >= text.size()) break;
            p = para_end + mark;
            if (p >= text.size() && mark) {
                // The paragraph after the last mark is empty.
                const auto& f = doc.char_table[doc.chars[text.size() - 1]];
                const auto m = offscreen::metrics(styled(f));
                Line empty;
                empty.start = empty.end = empty.next = text.size();
                empty.y = y;
                empty.ascent = m.ascent;
                empty.height = m.ascent + m.descent;
                empty.x = {0};
                const auto& epf = doc.para_table[doc.end_para];
                const int tab = epf.numbering ? std::max<int>(epf.numbering_tab, epf.offset) : 0;
                empty.left = std::max(0, px(epf.start + tab));
                if (epf.numbering) {
                    empty.label = label_of(epf, epf.numbering == pf.numbering ? number + 1 : 0);
                    empty.label_x = -px(tab);
                    empty.label_style = styled(f);
                }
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
        // RichEdit 2.0 takes a point above or below the control to the
        // start of the line.
        if (!version5 && (y < host.area.top || y > host.area.bottom)) x = r.left - scroll_x;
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

    // The character whose cell contains a client point, if there is one.
    std::optional<std::size_t> character_at(Host& host, int x, int y) {
        layout(host);
        const auto r = text_rect(host);
        if (x < r.left || x >= r.right || y < r.top || y >= r.bottom) return {};
        x += scroll_x - r.left;
        y += scroll_y - r.top;
        for (const auto& line : lines) {
            if (y < line.y || y >= line.y + line.height) continue;
            for (std::size_t k = 0; k + 1 < line.x.size(); ++k)
                if (x >= line.left + line.x[k] && x < line.left + line.x[k + 1]) return line.start + k;
        }
        return {};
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

    // The control shows a scroll bar when its text starts to need one and
    // hides it when the text fits again. In between, a program's own
    // ShowScrollBar or style change stands. The range keeps its last value
    // while the text fits.
    void update_scrollbars(Host& host, bool force = false) {
        if (!host.scrollbar) return;
        const auto r = text_rect(host);
        auto bar = [&](int index, Word bit, int content, int view, int position) {
            if (!(bars & bit)) return;
            const bool needed = content > view;
            auto& shown = bar_needed[std::size_t(index)];
            if (needed) host.scrollbar(index, 0, std::max(0, content - 1), unsigned(view), position);
            if (needed != shown || (force && needed)) {
                if (needed) host.style |= bit;
                else if (!(host.style & es_disablenoscroll)) host.style &= ~bit;
                style = host.style;
            }
            shown = needed;
        };
        bar(1, ws_vscroll, content_height, std::max(1, r.bottom - r.top), scroll_y);
        bar(0, ws_hscroll, content_width, std::max(1, r.right - r.left), scroll_x);
    }

    void create_scrollbars(Host& host) {
        if (host.style & es_disablenoscroll) {
            if (host.scrollbar && (bars & ws_vscroll)) host.scrollbar(1, 0, 1, 0, 0);
            if (host.scrollbar && (bars & ws_hscroll)) host.scrollbar(0, 0, 1, 0, 0);
        } else host.style &= ~bars;
        style = host.style;
        layout(host);
        update_scrollbars(host);
    }

    // Scrolls so the caret is inside the formatting rectangle.
    void show_caret(Host& host) { show_position(host, position()); }

    void show_position(Host& host, std::size_t at) {
        layout(host);
        const std::pair before{scroll_x, scroll_y};
        const auto r = text_rect(host);
        const auto& line = lines[line_of(at)];
        const int view = std::max(1, r.bottom - r.top);
        if (line.y < scroll_y) scroll_y = line.y;
        else if (line.y + line.height > scroll_y + view) scroll_y = line.y + line.height - view;
        const auto offset = std::min(at, line.end) - line.start;
        const int x = line.left + line.x[std::min(offset, line.x.size() - 1)];
        const int width = std::max(1, r.right - r.left);
        if (x < scroll_x) scroll_x = std::max(0, x - width / 3);
        else if (x >= scroll_x + width) scroll_x = x - width + width / 3;
        scroll_y = std::max(0, scroll_y);
        update_scrollbars(host);
        needs_paint = true;
        if (host.scrolled && before != std::pair{scroll_x, scroll_y})
            host.scrolled(before.first - scroll_x, before.second - scroll_y);
        if (host.view_changed) host.view_changed();
    }

    // ------------------------------------------------------------ drawing

    void paint(Host& host) {
        layout(host);
        auto& canvas = host.canvas;
        const Color back = background;
        if (!host.transparent) canvas.fill(host.area, back);
        std::vector<std::pair<Word, Rect>> drawn;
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
            if (!line.label.empty())
                canvas.text(clip, r.left + line.left + line.label_x - scroll_x,
                            base - offscreen::metrics(line.label_style).ascent, line.label, 0, back, false, line.label_style);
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
                    if (run.object_height) {
                        drawn.push_back({char_at(a).object, {x0, base - run.object_height, x1, base}});
                        continue;
                    }
                    std::u16string piece = password ? std::u16string(b - a, password) : doc.text.substr(a, b - a);
                    for (auto& ch : piece) if (ch == 0x0b) ch = u' ';
                    const auto m = offscreen::metrics(run.style);
                    canvas.text(clip, x0, base - m.ascent - run.rise, piece, ink, fill, false, run.style);
                }
            }
        }
        if (host.focused && s == e && !host.text_notify) {
            const auto [x, y] = point_of(host, position());
            const auto& line = lines[line_of(position())];
            canvas.fill({x, y, x + 1, y + line.height}, 0);
        }
        canvas.present();
        needs_paint = false;
        if (!drawn.empty()) draw_objects(host, drawn);
    }

    // Embedded objects paint themselves through IViewObject::Draw.
    void draw_objects(Host& host, const std::vector<std::pair<Word, Rect>>& drawn) {
        if (!host.services || !host.hwnd) return;
        auto& services = *host.services;
        auto& c = host.call;
        const Va dc = services.system(c, "GetDC", {host.hwnd});
        const Va page = host.scratch(48);
        static constexpr Guid view_object{0x0d, 1, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
        for (const auto& [key, rect] : drawn) {
            const auto it = objects.find(key);
            if (it == objects.end() || !it->second.object) continue;
            const auto object = it->second.object;
            const auto aspect = it->second.aspect;
            c.memory.write(page, view_object);
            c.memory.write<Va>(page + 16, 0);
            if (Word(services.method(c, object, 0, {page, page + 16}))) continue;
            const Va view = c.memory.read<Va>(page + 16);
            if (!view) continue;
            c.memory.write(page + 24, std::array<std::int32_t, 4>{rect.left, rect.top, rect.right, rect.bottom});
            services.method(c, view, 3, {aspect, Va(-1), 0, 0, 0, dc, page + 24, 0, 0, 0});
            services.method(c, view, 2);
        }
        services.system(c, "ReleaseDC", {host.hwnd, dc});
    }

    // ------------------------------------------------------ notifications

    void command(Host& host, Word code) {
        if (host.text_notify) {
            // EN_CHANGE carries a CHANGENOTIFY {change type, undo cookie}.
            Va data = 0;
            if (code == en_change) {
                data = host.scratch(16);
                host.call.memory.write(data, std::array<Va, 2>{4, 0});   // CN_TEXTCHANGED
            }
            host.text_notify(code, data);
            return;
        }
        if (host.parent) host.parent(0x111, (Va(code) << 16) | (host.id & 0xffff), host.hwnd);
    }

    Va notify(Host& host, Word code, const std::vector<std::uint8_t>& tail) {
        if (!host.parent && !host.text_notify) return 0;
        std::vector<std::uint8_t> record(24 + tail.size());
        std::memcpy(record.data(), &host.hwnd, 8);
        std::memcpy(record.data() + 8, &host.id, 8);
        std::memcpy(record.data() + 16, &code, 4);
        std::copy(tail.begin(), tail.end(), record.begin() + 24);
        const auto address = host.scratch(record.size());
        host.call.memory.write(address, record.data(), record.size());
        if (host.text_notify) return host.text_notify(code, address);
        return host.parent(0x4e, host.id, address);
    }

    // A control without the focus scrolls to its caret after a program's
    // edit only when it shows the selection (ES_NOHIDESEL).
    bool follows_caret(const Host& host) const { return host.focused || host.text_notify || (options & es_nohidesel); }

    // SendMessageW passes a string as it is, so RTF may arrive in 8 bits.
    static bool narrow_rtf(Host& host, Va address) {
        std::string head;
        for (Va i = 0; i < 6; ++i) {
            const char ch = host.call.memory.read<char>(address + i);
            if (!ch) break;
            head.push_back(ch);
        }
        return head.starts_with("{\\rtf") || head == "{\\urtf";
    }

    void after_change(Host& host, bool content) {
        if (content) {
            layout(host);
            clamp_scroll(host);
            // RichEdit 2.0 sends EN_UPDATE whatever the event mask says; a
            // windowless control sends it from TxDraw.
            // An invisible window does not get it.
            if (((event_mask & enm_update) || !legacy) && !host.text_notify && (host.style & ws_visible))
                command(host, en_update);
            if (event_mask & enm_change) {
                // The parent may edit the text without another EN_CHANGE.
                event_mask &= ~enm_change;
                command(host, en_change);
                event_mask |= enm_change;
            }
            if (event_mask & enm_requestresize) request_resize(host);
        }
        selection_changed(host);
    }

    // Plain text for other programs: CR LF line ends, and a space for an
    // embedded object.
    std::u16string plain(std::size_t from, std::size_t to, bool crlf) const {
        auto text = doc.range(from, to, crlf);
        std::ranges::replace(text, char16_t(0xfffc), u' ');
        return text;
    }

    bool copy(Host& host, std::size_t from, std::size_t to) {
        if (selection_start() == selection_end() && from == to) return false;
        if (!host.services || password) return false;
        const auto rtf = text_mode & 1 ? std::string{} : rtf::write(doc, from, to, default_format, selection_end() > doc.size());
        return host.services->copy(host.call, host.hwnd, plain(from, to, !legacy), rtf);
    }

    void paste(Host& host, unsigned format) {
        if (read_only() || !host.services) return;
        const auto data = host.services->paste(host.call, host.hwnd, format);
        if (detached) return;
        if (data.rtf && !(text_mode & 1) && rtf::detect(*data.rtf)) insert_stream(*data.rtf, 5);
        else if (!data.text || !replace_selection(*data.text, true, 5, false, &host)) return;
        show_caret(host);
        after_change(host, true);
    }

    // Inserts RTF over the selection as one undoable step.
    void insert_stream(const std::string& bytes, int kind) {
        auto parsed = rtf::read(bytes, insertion_format(), doc.para_table[doc.para_at(start())]);
        if (!multiline())
            if (auto at = parsed.text.find(u'\r'); at != parsed.text.npos) {
                parsed.text.resize(at);
                parsed.chars.resize(at);
                parsed.paras.resize(at);
            }
        insert_rtf(parsed, false);
        if (!undo.empty() && undo_mode == Undo::on) undo.back().kind = kind;
    }

    void selection_changed(Host& host) {
        const std::pair now{selection_start(), selection_end()};
        if (now == last_selection) return;
        last_selection = now;
        needs_paint = true;
        if (!(event_mask & enm_selchange)) return;
        std::vector<std::uint8_t> tail(16, 0);
        const std::int32_t range[2]{std::int32_t(now.first), std::int32_t(now.second)};
        std::memcpy(tail.data(), range, 8);
        const std::uint16_t type = std::uint16_t(selection_type());
        std::memcpy(tail.data() + 8, &type, 2);
        notify(host, en_selchange, tail);
    }

    // SEL_TEXT 1, SEL_OBJECT 2, SEL_MULTICHAR 4, SEL_MULTIOBJECT 8.
    Word selection_type() const {
        const auto from = selection_start(), to = selection_end();
        std::size_t embedded = 0;
        for (auto i = from; i < to && i < doc.size(); ++i) embedded += char_at(i).object != 0;
        const auto characters = to - from - embedded;
        return (characters ? 1 : 0) | (characters > 1 ? 4 : 0) | (embedded ? 2 : 0) | (embedded > 1 ? 8 : 0);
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

    bool link_event(Host& host, Word id, Va w, Va l) {
        if (!(event_mask & enm_link)) return false;
        const auto hit = character_at(host, std::int16_t(l & 0xffff), std::int16_t((l >> 16) & 0xffff));
        if (!hit || !(char_at(*hit).effects & cfm_link)) return false;
        std::size_t a = *hit, b = *hit;
        while (a > 0 && (char_at(a - 1).effects & cfm_link)) --a;
        while (b < story_end() && (char_at(b).effects & cfm_link)) ++b;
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

    std::optional<std::pair<CharFormat, Word>> read_char(Call& call, Va address, const CharFormat& base) {
        if (!address) return {};
        auto& m = call.memory;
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
            const Va tail = address + (wide ? 90 : 58);  // wWeight follows the padded CHARFORMAT
            if (mask & cfm_weight) {
                f.weight = m.read<std::uint16_t>(tail + 2);
                f.effects = f.weight >= 551 ? f.effects | cfm_bold : f.effects & ~cfm_bold;
            }
            if (mask & cfm_spacing) f.spacing = m.read<std::int16_t>(tail + 4);
            if (mask & cfm_backcolor) {
                f.effects = (f.effects & ~cfe_autobackcolor) | (effects & cfe_autobackcolor);
                f.back = read32(m, tail + 6) & 0xffffff;
            }
            if (mask & cfm_lcid) f.lcid = read32(m, tail + 10);
            if (mask & cfm_style) f.style = m.read<std::int16_t>(tail + 18);
            if (mask & cfm_kerning) f.kerning = m.read<std::uint16_t>(tail + 20);
            if (mask & cfm_underlinetype) {
                f.underline_type = m.read<std::uint8_t>(tail + 22);
                // The type alone turns underlining on or off.
                if (!(mask & cfm_underline))
                    f.effects = f.underline_type ? f.effects | cfm_underline : f.effects & ~cfm_underline;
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
            put(tail + 2, std::uint16_t(f.weight));
            put(tail + 4, std::int16_t(f.spacing));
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
        auto apply = [&](const CharFormat& base) { return read_char(host.call, address, base); };
        const bool plain_text = text_mode & 1;
        // Formats [a, b); a range past the text includes the final mark.
        auto apply_range = [&](std::size_t a, std::size_t b) {
            auto change = doc.snapshot(a, b);
            for (std::size_t i = a; i < b; ++i)
                if (auto f = apply(char_at(i))) (i < doc.size() ? doc.chars[i] : doc.end_char) = format_index(f->first);
            remember(std::move(change), 0, false);
            insertion.reset();
            modified = true;
            changed();
        };
        if (scf & 4) {
            if (plain_text)
                if (auto f = apply(default_format)) default_format = f->first;
            apply_range(0, doc.size() + 1);
            return 1;
        }
        if (scf & 3) {
            if (plain_text) return 0;
            auto a = selection_start(), b = selection_end();
            if (a == b && scf & 2 && doc.text.empty()) b = 1;
            if (scf & 2 && a == b) {
                while (a > 0 && Document::word_char(doc.text[a - 1])) --a;
                while (b < doc.size() && Document::word_char(doc.text[b])) ++b;
            }
            if (a == b) {
                if (auto f = apply(insertion_format())) insertion = f->first;
                return 1;
            }
            if (read_only()) return 0;
            apply_range(a, b);
            return 1;
        }
        // SCF_DEFAULT.
        if (auto f = apply(default_format)) {
            if (char_at(doc.size()) == default_format) doc.end_char = format_index(f->first);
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
        const auto a = selection_start(), b = selection_end();
        if (a == b) {
            write_char(host, address, insertion_format(), cfm_all2);
            return cfm_all2;
        }
        // Effects that only part of the selection has are reported as set,
        // with their mask bits clear.
        const auto mask = agreement(a, b);
        auto f = char_at(a);
        for (std::size_t i = a + 1; i < b; ++i) f.effects |= char_at(i).effects & ~mask & (cfm_effects2 & 0x3ffffff);
        write_char(host, address, f, mask);
        return mask;
    }

    // --------------------------------------------------------- PARAFORMAT

    std::optional<std::pair<ParaFormat, Word>> read_para(Call& call, Va address, const ParaFormat& base) {
        if (!address) return {};
        auto& m = call.memory;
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
            const int count = std::clamp<int>(m.read<std::int16_t>(address + 26), 0, 32);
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
            auto f = read_para(host.call, address, doc.para_table[doc.para_at(p)]);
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
    std::size_t insert_rtf(rtf::Parsed parsed, bool whole) {
        if (!multiline()) parsed.keep_first_line();
        else if (whole) parsed.drop_final_mark(legacy);
        if (legacy) parsed.expand_marks();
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
        if (whole) {
            doc.end_char = format_index(parsed.last_char);
            limit = std::max(limit, doc.size());
            undo.clear();
            redo.clear();
        } else remember(std::move(change), 0, false);
        anchor = caret = at + parsed.text.size();
        insertion.reset();
        modified = true;
        changed();
        return parsed.text.size();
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
        if (read_only() && selection) return 0;
        const bool rich = format == 2 || format == 3;
        if (!selection) {
            doc.clear();
            anchor = caret = 0;
            undo.clear();
            redo.clear();
        }
        Va count = 0;
        // RichEdit 1.0 reads any group as RTF.
        if (rich && !data.empty() && !rtf::detect(data) && !(legacy && data.front() == '{')) {
            m.write<Word>(address + 8, Word(-16));  // not RTF: nothing is read
        } else if (rich) {
            count = insert_rtf(rtf::read(data, selection ? insertion_format() : default_format,
                                         selection ? doc.para_table[doc.para_at(start())] : ParaFormat{}), !selection);
        } else {
            // The result counts bytes, a byte order mark included.
            count = data.size();
            Word code_page = (flags & 0x10) ? 1200 : (flags & 0x20) ? Word(flags >> 16) : 65001;
            std::string_view bytes = data;
            if (code_page != 1200 && bytes.starts_with("\xef\xbb\xbf")) { bytes.remove_prefix(3); code_page = 65001; }
            const auto text = decode(bytes, code_page);
            if (!selection) {
                const auto kept = std::exchange(limit, std::string::npos);
                replace_selection(text, false, 0, false, &host, default_format);
                limit = std::max(kept, doc.size());
            } else replace_selection(text, true, 0, false, &host);
        }
        if (!selection) anchor = caret = 0;
        modified = true;
        changed();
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
        const bool final = !selection || selection_end() > doc.size();
        std::string data;
        if (format == 2 || format == 3) data = rtf::write(doc, a, b, default_format, final);
        else {
            const Word code_page = (flags & 0x10) ? 1200 : (flags & 0x20) ? Word(flags >> 16) : 65001;
            data = encode(doc.range(a, b, true), code_page);
        }
        constexpr Va chunk = 4096;
        const auto buffer = host.scratch(chunk + 16);
        std::size_t sent = 0;
        bool short_write = false;
        Word error = 0;
        while (sent < data.size()) {
            const auto n = std::min<std::size_t>(chunk, data.size() - sent);
            m.write(buffer, data.data() + sent, n);
            m.write<std::int32_t>(buffer + chunk, std::int32_t(n));
            const std::array<Va, 4> args{cookie, buffer, Va(n), buffer + chunk};
            error = Word(host.call.callback(callback, args));
            const auto written = m.read<std::int32_t>(buffer + chunk);
            if (error || written <= 0) break;
            // Bytes that the callback did not take are not sent again.
            short_write |= std::size_t(written) != n;
            sent += n;
        }
        m.write<Word>(address + 8, error);
        return short_write ? 0 : sent;
    }

    // EM_FORMATRANGE: FORMATRANGE {hdc@0, hdcTarget@8, rc@16, rcPage@32,
    // chrg@48}, rectangles in twips. Lays the text out for the page width
    // and returns the first position that does not fit.
    Va format_page(Host& host, bool draw, Va address) {
        auto& m = host.call.memory;
        if (!address) { band = {}; return doc.size(); }
        const Va dc = m.read<Va>(address);
        const auto rc = m.read<std::array<std::int32_t, 4>>(address + 16);
        const auto range = m.read<std::array<std::int32_t, 2>>(address + 48);
        const long last = range[1] < 0 || range[1] > long(doc.size()) ? long(story_end()) : range[1];
        const long from = std::clamp(long(range[0]), 0l, last);
        const auto [next, bottom] = page(host, draw ? dc : 0, rc, from, last);
        m.write<std::int32_t>(address + 28, rc[1] + bottom * twips_per_pixel);
        band = {dc, from, next};
        return Va(next);
    }

    // EM_DISPLAYBAND draws what the last EM_FORMATRANGE measured.
    struct Band { Va dc{}; long from{}, to{}; } band;
    Va display_band(Host& host, Va address) {
        if (!address || !band.dc) return 0;
        page(host, band.dc, host.call.memory.read<std::array<std::int32_t, 4>>(address), band.from, band.to);
        return 1;
    }

    // Lays out [from, last) in a rectangle in twips and draws what fits when
    // there is a device context. Returns the end of it and its height.
    std::pair<long, int> page(Host& host, Va dc, const std::array<std::int32_t, 4>& rc, long from, long last) {
        // The page has its own layout, without zoom, scrolling or selection.
        struct Page {
            Impl& text;
            std::vector<Line> lines;
            Word numerator, denominator;
            int x, y, height, width;
            bool set, hidden, wrapping;
            Rect rect;
            explicit Page(Impl& t) : text(t), lines(std::move(t.lines)), numerator(std::exchange(t.zoom_numerator, 0)),
                denominator(std::exchange(t.zoom_denominator, 0)), x(std::exchange(t.scroll_x, 0)),
                y(std::exchange(t.scroll_y, 0)), height(t.content_height), width(t.content_width),
                set(std::exchange(t.rect_set, true)), hidden(std::exchange(t.hide_selection, true)),
                wrapping(std::exchange(t.wrap, true)), rect(t.format_rect) { t.layout_valid = false; }
            ~Page() {
                text.lines = std::move(lines);
                text.zoom_numerator = numerator;
                text.zoom_denominator = denominator;
                text.scroll_x = x;
                text.scroll_y = y;
                text.content_height = height;
                text.content_width = width;
                text.rect_set = set;
                text.hide_selection = hidden;
                text.wrap = wrapping;
                text.format_rect = rect;
                text.layout_valid = false;
            }
        } saved(*this);
        const int width = std::max(1, (rc[2] - rc[0]) / twips_per_pixel);
        const int height = std::max(1, (rc[3] - rc[1]) / twips_per_pixel);
        format_rect = {0, 0, width, height};
        layout(host);
        const auto first = line_of(std::size_t(from));
        std::size_t count = 0;
        int bottom = 0;
        long next = last;
        for (auto i = first; i < lines.size(); ++i) {
            const auto& line = lines[i];
            if (i > first && long(line.start) >= last) break;
            if (count && line.y + line.height - lines[first].y > height) { next = long(line.start); break; }
            bottom = line.y + line.height - lines[first].y;
            ++count;
        }
        if (dc && host.services) {
            scroll_y = lines[first].y;
            lines.resize(first + count);
            const Rect area{rc[0] / twips_per_pixel, rc[1] / twips_per_pixel, rc[0] / twips_per_pixel + width,
                            rc[1] / twips_per_pixel + bottom};
            host.services->draw(dc, area, true, [&](offscreen::Surface& surface) {
                Host target{host.call, host.hwnd, host.id, host.style, surface, surface.area()};
                target.transparent = true;
                paint(target);
            });
        }
        return {next, bottom};
    }

    // ------------------------------------------------------------- input

    std::size_t word_left(std::size_t p) const {
        if (p > 0 && doc.text[p - 1] == u'\r') return p - 1;
        while (p > 0 && !Document::word_char(doc.text[p - 1]) && doc.text[p - 1] != u'\r') --p;
        while (p > 0 && Document::word_char(doc.text[p - 1])) --p;
        return p;
    }
    std::size_t word_right(std::size_t p) const {
        if (p < doc.size() && doc.text[p] == u'\r') return p + 1;
        while (p < doc.size() && Document::word_char(doc.text[p])) ++p;
        while (p < doc.size() && !Document::word_char(doc.text[p]) && doc.text[p] != u'\r') ++p;
        return p;
    }
    // A program's EDITWORDBREAKPROC gets UTF-16 text and its size in bytes.
    std::optional<Va> custom_break(Host& host, std::size_t p, Word code) {
        if (!word_break) return {};
        const auto size = doc.size();
        const auto page = host.scratch((size + 1) * 2);
        host.call.memory.write(page, doc.text.c_str(), (size + 1) * 2);
        const std::array<Va, 4> args{page, p, size * 2, code};
        return Va(std::int64_t(std::int32_t(host.call.callback(word_break, args))));
    }
    std::size_t move_word(Host& host, std::size_t p, bool right) {
        if (const auto at = custom_break(host, p, right ? 5 : 4))   // WB_MOVEWORDRIGHT, WB_MOVEWORDLEFT
            return std::size_t(std::clamp<std::int64_t>(std::int64_t(*at), 0, std::int64_t(doc.size())));
        return right ? word_right(p) : word_left(p);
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
            else move_caret(host, control ? move_word(host, position(), false) : step_back(position()), shift);
            return true;
        case 0x27: // VK_RIGHT
            if (!shift && start() != end()) move_caret(host, end(), false);
            else move_caret(host, control ? move_word(host, position(), true) : step_forward(position()), shift);
            return true;
        case 0x26: case 0x28: { // VK_UP, VK_DOWN
            const auto line = line_of(position());
            const auto target = key == 0x26 ? (line ? line - 1 : 0) : std::min(lines.size() - 1, line + 1);
            const auto [x, y] = point_of(host, position());
            const auto r = text_rect(host);
            move_caret(host, position_at(host, x, r.top + lines[target].y - scroll_y), shift);
            return true;
        }
        case 0x24: // VK_HOME
            move_caret(host, control ? 0 : lines[line_of(position())].start, shift);
            return true;
        case 0x23: // VK_END
            move_caret(host, control ? doc.size() : lines[line_of(position())].end, shift);
            return true;
        case 0x21: case 0x22: { // VK_PRIOR, VK_NEXT
            const auto r = text_rect(host);
            const int page = std::max(1, r.bottom - r.top);
            const auto [x, y] = point_of(host, position());
            scroll_y += key == 0x21 ? -page : page;
            clamp_scroll(host);
            move_caret(host, position_at(host, x, y), shift);
            return true;
        }
        case 0x2d: // VK_INSERT
            if (control) copy(host, start(), end());
            else if (shift) paste(host, 0);
            else return false;
            return true;
        case 0x43: // Ctrl+C
            if (!control) return false;
            copy(host, start(), end());
            return true;
        case 0x56: // Ctrl+V
            if (!control) return false;
            paste(host, 0);
            return true;
        case 0x58: // Ctrl+X
            if (!control) return false;
            cut(host);
            return true;
        case 0x08: // VK_BACK
            backspace(host, control);
            return true;
        case 0x0d: // VK_RETURN
            if (dialog_mode && !(style & es_wantreturn) && !control) {
                press_default_button(host);
                return true;
            }
            // RichEdit 1.0 takes it from WM_CHAR.
            if (!multiline() || read_only() || legacy) return true;
            // Shift+Enter breaks the line within its paragraph.
            if (replace_selection(shift && !legacy && !(text_mode & 1) ? u"\v" : u"\r", true, 1, true, &host)) after_change(host, true);
            show_caret(host);
            return true;
        case 0x1b: // VK_ESCAPE
            if (dialog_mode && dialog && host.services) host.services->system(host.call, "PostMessageW", {dialog, 0x10, 0, 0});
            return true;
        case 0x09: // VK_TAB
            if (!dialog_mode || !dialog || !host.services) return true;
            if (control) {
                if (!read_only() && multiline() && replace_selection(u"\t", true, 1, true, &host)) after_change(host, true);
                show_caret(host);
            } else host.services->system(host.call, "SendMessageW", {dialog, 0x28, shift ? 1u : 0u, 0});
            return true;
        case 0x2e: // VK_DELETE
            if (shift && !control && start() != end()) { cut(host); return true; }
            if (read_only()) return true;
            if (start() == end()) anchor = position(), caret = control ? word_right(anchor) : step_forward(anchor);
            if (replace_selection(u"", true, 2, false, &host)) after_change(host, true);
            show_caret(host);
            return true;
        case 0x41: // Ctrl+A
            if (control) { anchor = 0; caret = story_end(); needs_paint = true; return true; }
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

    void cut(Host& host) {
        if (read_only() || !copy(host, start(), end())) return;
        if (replace_selection(u"", true, 4, false, &host)) after_change(host, true);
        show_caret(host);
    }

    void backspace(Host& host, bool word) {
        if (read_only()) return;
        if (start() == end()) {
            caret = position();
            anchor = word ? word_left(caret) : step_back(caret);
            if (anchor == caret) return;
            // Correcting what was just typed is part of typing it.
            if (undo_mode == Undo::on && grouping && !undo.empty() && undo.back().typing &&
                undo.back().start + undo.back().count == caret && undo.back().count >= caret - anchor) {
                const auto count = caret - anchor;
                doc.replace(anchor, count, {}, 0);
                undo.back().count -= count;
                redo.clear();
                caret = anchor;
                insertion.reset();
                modified = true;
                changed();
                show_caret(host);
                after_change(host, true);
                return;
            }
        }
        if (replace_selection(u"", true, 2, false, &host)) after_change(host, true);
        show_caret(host);
    }

    // Enter in a dialog presses its default button (DM_GETDEFID).
    void press_default_button(Host& host) {
        if (!dialog || !host.services) return;
        auto& services = *host.services;
        const auto id = services.system(host.call, "SendMessageW", {dialog, 0x400, 0, 0});
        if ((id >> 16) != 0x534b) return;     // DC_HASDEFID
        const auto button = services.system(host.call, "GetDlgItem", {dialog, id & 0xffff});
        if (!button) return;
        services.system(host.call, "SendMessageW", {dialog, 0x28, button, 1});
        services.system(host.call, "PostMessageW", {button, wm_keydown, 0x0d, 0x1c0001});
    }

    // WM_CHAR. Enter, Tab in a dialog and Backspace are done with WM_KEYDOWN.
    bool character(Host& host, char16_t ch) {
        if (read_only()) return false;
        if (legacy && ch == u'\r' && multiline() && !(dialog_mode && !(style & es_wantreturn))) {
            if (replace_selection(u"\r\n", true, 1, true, &host)) after_change(host, true);
            show_caret(host);
            return true;
        }
        if (ch < 32 && ch != u'\t') return false;
        if (ch == 0x7f) return false;
        if (ch == u'\t' && (!multiline() || dialog_mode)) return false;
        if (replace_selection(std::u16string_view(&ch, 1), true, 1, true, &host)) after_change(host, true);
        show_caret(host);
        return true;
    }

    bool undo_step(Host& host) {
        if (undo.empty() || undo_mode != Undo::on) return false;
        Change record;
        const int group = undo.back().group;
        do {
            record = std::move(undo.back());
            undo.pop_back();
            auto inverse = doc.apply(record);
            inverse.anchor = anchor;
            inverse.caret = caret;
            redo.push_back(std::move(inverse));
        } while (group && !undo.empty() && undo.back().group == group);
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
        if (redo.empty() || undo_mode != Undo::on) return false;
        Change record;
        const int group = redo.back().group;
        do {
            record = std::move(redo.back());
            redo.pop_back();
            auto inverse = doc.apply(record);
            inverse.anchor = anchor;
            inverse.caret = caret;
            undo.push_back(std::move(inverse));
        } while (group && !redo.empty() && redo.back().group == group);
        anchor = caret = std::min(record.start + record.text.size(), doc.size());
        grouping = false;
        modified = true;
        changed();
        after_change(host, true);
        return true;
    }

    // ------------------------------------------------------------ messages

    std::optional<Va> message(Host& host, Word id, Va w, Va l) {
        const auto result = handle(host, id, w, l);
        settle(host);
        return result;
    }

    // Embedded objects that no text or undo record uses any more go away
    // once the operation that removed them is complete.
    void settle(Host& host) {
        if (objects_changed && host.services && !detached) {
            objects_changed = false;
            host.services->collect(host.call, *this);
        }
    }

    std::optional<Va> handle(Host& host, Word id, Va w, Va l) {
        style = host.style;
        auto& m = host.call.memory;
        switch (id) {
        case wm_create:
            dialog = host.parent_hwnd;
            client_size = {host.area.right, host.area.bottom};
            create_scrollbars(host);
            return 0;
        case wm_erasebkgnd: return 1;
        case wm_paint: paint(host); return 0;
        case wm_size:
            if (rect_set) {
                // EM_SETRECT's rectangle keeps its margins.
                format_rect.right += host.area.right - client_size.first;
                format_rect.bottom += host.area.bottom - client_size.second;
            }
            client_size = {host.area.right, host.area.bottom};
            layout_valid = false;
            needs_paint = true;
            clamp_scroll(host);
            return 0;
        case wm_getdlgcode: {
            if (l) dialog_mode = true;   // asked by IsDialogMessage
            Va code = 0x83;              // DLGC_WANTCHARS | DLGC_WANTTAB | DLGC_WANTARROWS
            if (!(style & es_savesel)) code |= 8;  // DLGC_HASSETSEL
            if (multiline()) code |= 4;  // DLGC_WANTMESSAGE
            return code;
        }
        case wm_setfocus:
            needs_paint = true;
            command(host, en_setfocus);
            return 0;
        case wm_killfocus:
            needs_paint = true;
            grouping = false;
            command(host, en_killfocus);
            return 0;
        case wm_enable: needs_paint = true; return 0;
        case wm_stylechanged: layout_valid = false; needs_paint = true; return {};
        case wm_settext: {
            if (!l) { set_text(u"", false); after_change(host, true); return 1; }
            // RichEdit 2.0 and 3.0 recognize RTF only as 8-bit text, which an
            // ANSI window receives and SendMessageW may also be given.
            const bool narrow = narrow_rtf(host, l);
            const auto text = narrow ? std::u16string{} : host.call.wide(l, 1u << 24);
            const auto bytes = narrow ? host.call.narrow(l, 1u << 26) : acp::encode(text);
            if (!legacy && rtf::detect(bytes) && (narrow || !unicode || version5)) {
                anchor = 0;
                caret = doc.size();
                doc.clear();
                anchor = caret = 0;
                insert_rtf(rtf::read(bytes, default_format, ParaFormat{}), true);
                anchor = caret = 0;
                modified = false;
            } else set_text(text, false);
            scroll_x = scroll_y = 0;
            after_change(host, true);
            return 1;
        }
        case wm_gettextlength: return doc.range(0, doc.size(), !legacy).size();
        case wm_gettext: return put_string(host, l, std::size_t(w), plain(0, doc.size(), !legacy), true);
        case wm_setfont: {
            font_handle = w;
            if (!w) {
                default_format = CharFormat{};
                for (auto& ch : doc.chars) ch = format_index(default_format);
                doc.end_char = format_index(default_format);
                insertion.reset();
                changed();
            } else if (const auto* font = host.font ? host.font(w) : nullptr) {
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
                doc.end_char = format_index(f);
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
        case wm_keyup: return filtered(host, id, w, l) ? std::optional<Va>(0) : std::nullopt;
        case wm_lbuttondown: case wm_lbuttondblclk: {
            if (filtered(host, id, w, l)) return 0;
            const int x = std::int16_t(l & 0xffff), y = std::int16_t((l >> 16) & 0xffff);
            if (link_event(host, id, w, l)) return 0;
            const auto at = position_at(host, x, y);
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
            if (!dragging) { link_event(host, id, w, l); return 0; }
            if (const auto at = position_at(host, x, y); at != caret) {
                caret = at;
                needs_paint = true;
                show_caret(host);
                selection_changed(host);
            }
            return 0;
        }
        case wm_lbuttonup: {
            if (dragging) {
                dragging = false;
                if (host.capture) host.capture(false);
            }
            if (filtered(host, id, w, l)) return 0;
            link_event(host, id, w, l);
            return 0;
        }
        case wm_rbuttondown: case wm_rbuttonup: case wm_rbuttondblclk:
            if (filtered(host, id, w, l) || link_event(host, id, w, l)) return 0;
            return {};
        case wm_setcursor: {
            if (w != host.hwnd || !host.services || !(event_mask & enm_link)) return {};
            const Va point = host.scratch(8);
            host.services->system(host.call, "GetCursorPos", {point});
            host.services->system(host.call, "ScreenToClient", {host.hwnd, point});
            if (detached) return 0;
            const auto at = m.read<std::array<std::int32_t, 2>>(point);
            const auto hit = character_at(host, at[0], at[1]);
            if (!hit || !(char_at(*hit).effects & cfm_link)) return {};
            if (!link_event(host, id, 0, Va(Word(std::uint16_t(at[0])) | (Word(std::uint16_t(at[1])) << 16))) && !detached)
                host.services->system(host.call, "SetCursor", {host.services->system(host.call, "LoadCursorW", {0, 32649})});
            return 1;
        }
        case wm_mousewheel: {
            const int delta = std::int16_t((w >> 16) & 0xffff);
            if ((w & 8) || (host.pressed && host.pressed(0x11))) {
                // Ctrl+wheel zooms in steps of ten percent, from 10% to 500%.
                const int now = zoom_denominator ? int(std::int64_t(zoom_numerator) * 100 / zoom_denominator) : 100;
                const int next = now + (delta > 0 ? 10 : -10);
                if (delta && next >= 10 && next <= 500) {
                    zoom_numerator = Word(next);
                    zoom_denominator = 100;
                    layout_valid = false;
                    needs_paint = true;
                    clamp_scroll(host);
                }
                return 0;
            }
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
                // Dragging the thumb is not reported.
                if ((event_mask & enm_scroll) && code != 4 && code != 5) command(host, en_vscroll);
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
        case wm_cut: cut(host); return 0;
        case wm_clear:
            if (read_only()) return 0;
            if (replace_selection(u"", true, 2, false, &host)) after_change(host, true);
            show_caret(host);
            return 0;
        case wm_copy: copy(host, start(), end()); return 0;
        case wm_paste: paste(host, 0); return 0;
        case wm_destroy: case wm_ncdestroy:
            if (host.services) host.services->detach(host.call, *this);
            return {};
        case wm_undo: case em_undo: return undo_step(host) ? 1 : 0;
        case em_redo: return redo_step(host) ? 1 : 0;
        case em_canundo: return !undo.empty();
        case em_canredo: return !redo.empty();
        case em_emptyundobuffer: undo.clear(); redo.clear(); grouping = false; return 0;
        case em_stopgrouptyping: grouping = false; return 0;
        case em_setundolimit: {
            undo_limit = std::int32_t(w) < 0 ? 100 : std::size_t(Word(w));
            if (undo_mode == Undo::off) undo_mode = Undo::on;
            while (undo.size() > undo_limit) undo.pop_front();
            if (!undo_limit) redo.clear();
            return undo_limit;
        }
        case em_getundoname: return undo.empty() ? 0 : Va(undo.back().kind);
        case em_getredoname: return redo.empty() ? 0 : Va(redo.back().kind);
        case em_getsel: {
            const auto from = selection_start(), to = selection_end();
            if (w) m.write<Word>(w, Word(from));
            if (l) m.write<Word>(l, Word(to));
            return to > 0xffff ? Va(-1) : Va(Word(from) | (Word(to) << 16));
        }
        case em_exgetsel:
            if (l) {
                const std::int32_t range[2]{std::int32_t(selection_start()), std::int32_t(selection_end())};
                m.write(l, range);
            }
            return 0;
        case em_setsel:
            select(long(std::int32_t(w)), long(std::int32_t(l)));
            show_caret(host);
            selection_changed(host);
            return selection_end();
        case em_exsetsel: {
            if (!l) return selection_end();
            const auto range = m.read<std::array<std::int32_t, 2>>(l);
            select(range[0], range[1]);
            show_caret(host);
            selection_changed(host);
            return selection_end();
        }
        case em_hideselection: hide_selection = w != 0; needs_paint = true; return 0;
        case em_selectiontype: return selection_type();
        case em_replacesel: {
            const auto text = l ? host.call.wide(l, 1u << 24) : std::u16string{};
            const auto bytes = acp::encode(text);
            if (!legacy && rtf::detect(bytes)) {
                const auto count = insert_rtf(rtf::read(bytes, insertion_format(), doc.para_table[doc.para_at(start())]), false);
                if (follows_caret(host)) show_caret(host);
                after_change(host, true);
                return count;
            }
            const bool done = replace_selection(text, w != 0, 0, false, &host);
            if (follows_caret(host)) show_caret(host);
            after_change(host, done);
            return text.size();
        }
        case em_gettextrange: {
            if (!l) return 0;
            const auto range = m.read<std::array<std::int32_t, 2>>(l);
            const Va buffer = m.read<Va>(l + 8);
            long a = range[0], b = range[1];
            if ((a == 0 && b == -1) || b > long(doc.size())) b = long(doc.size());
            if (a < 0 || a >= b) return 0;
            const auto text = plain(std::size_t(a), std::size_t(b), false);
            return put_string(host, buffer, text.size() * (unicode ? 1 : 4) + 1, text, unicode);
        }
        case em_getseltext: {
            const auto text = plain(start(), end(), false);
            return put_string(host, l, text.size() * (unicode ? 1 : 4) + 1, text, unicode);
        }
        case em_gettextex: {
            if (!w || !l) return 0;
            const Word bytes = read32(m, w), flags = read32(m, w + 4), code_page = read32(m, w + 8);
            const bool selection = flags & 2, crlf = flags & 1;
            const auto from = selection ? start() : 0, to = selection ? end() : doc.size();
            const auto text = crlf ? plain(from, to, true) : doc.range(from, to);
            // A CR LF pair that does not fit is left out as a whole.
            auto fitted = [&](std::size_t kept) { return crlf && kept < text.size() && kept && text[kept - 1] == u'\r' ? kept - 1 : kept; };
            if (code_page == 1200) {
                if (bytes < 2) return 0;
                return put_string(host, l, bytes / 2, text.substr(0, fitted(std::min<std::size_t>(text.size(), bytes / 2 - 1))), true);
            }
            if (!bytes) return 0;
            auto encoded = encode(text, code_page == 0 ? 65001 : code_page);
            if (encoded.size() >= bytes) {
                encoded.resize(bytes - 1);
                if (crlf && !encoded.empty() && encoded.back() == '\r') encoded.pop_back();
            }
            m.write(l, encoded.c_str(), encoded.size() + 1);
            return encoded.size();
        }
        case em_gettextlengthex: {
            if (!w) return Va(-2 & 0xffffffff);
            const Word flags = read32(m, w), code_page = read32(m, w + 4);
            if ((flags & 8) && (flags & 16)) return Va(0x80070057u);  // E_INVALIDARG
            const auto text = doc.range(0, doc.size(), (flags & 1) != 0);
            // GTL_PRECISE and GTL_CLOSE measure bytes unless GTL_NUMCHARS is set.
            if ((flags & 16) || ((flags & 6) && !(flags & 8)))
                return encode(text, code_page ? code_page : 65001).size();
            return text.size();
        }
        case em_settextex: {
            if (!w) return 0;
            const Word flags = read32(m, w), code_page = read32(m, w + 4);
            std::u16string text;
            std::string bytes;
            if (l) {
                if (code_page == 1200 && !narrow_rtf(host, l)) { text = host.call.wide(l, 1u << 24); bytes = acp::encode(text); }
                else {
                    bytes = host.call.narrow(l, 1u << 26);
                    if (bytes.starts_with("\xef\xbb\xbf")) bytes.erase(0, 3);
                    text = decode(bytes, code_page && code_page != 1200 ? code_page : 65001);
                }
            }
            const bool selection = flags & 2;
            std::size_t inserted = 0;
            if (!selection) { anchor = 0; caret = doc.size(); }
            if (rtf::detect(bytes)) {
                auto parsed = rtf::read(bytes, selection ? insertion_format() : default_format,
                                        selection ? doc.para_table[doc.para_at(start())] : ParaFormat{});
                if (!selection) { doc.clear(); anchor = caret = 0; }
                inserted = insert_rtf(std::move(parsed), !selection && !(flags & 1));
            } else if (!selection) {
                doc.clear();
                anchor = caret = 0;
                replace_selection(text, (flags & 1) != 0, 0, false, &host, default_format);
            } else {
                const auto at = start();
                replace_selection(text, (flags & 1) != 0, 0, false, &host);
                inserted = position() - at;
            }
            // Only text that can be undone counts as a change.
            if (!selection) { anchor = caret = 0; modified = (flags & 1) != 0; }
            if (follows_caret(host)) show_caret(host);
            after_change(host, true);
            return selection ? inserted : 1;
        }
        case em_getmodify: return modified ? Va(-1) : 0;
        case em_setmodify: modified = w != 0; return 0;
        case em_setreadonly:
            host.style = w ? (host.style | es_readonly) : (host.style & ~es_readonly);
            style = host.style;
            options = w ? options | es_readonly : options & ~es_readonly;
            needs_paint = true;
            return 1;
        case em_setoptions: {
            const Word value = Word(l), before = options;
            switch (Word(w)) {
            case 1: options = value; break;          // ECOOP_SET
            case 2: options |= value; break;         // ECOOP_OR
            case 3: options &= value; break;         // ECOOP_AND
            case 4: options ^= value; break;         // ECOOP_XOR
            default: break;
            }
            if (rect_set && ((before ^ options) & es_selectionbar)) {
                format_rect.left += options & es_selectionbar ? 8 : -8;
                layout_valid = false;
            }
            host.style = (host.style & ~option_styles) | (options & option_styles);
            style = host.style;
            needs_paint = true;
            return options;
        }
        case em_getoptions: return options;
        case em_seteventmask: return std::exchange(event_mask, Word(l));
        case em_geteventmask: return event_mask;
        case em_exlimittext: case em_limittext: {
            std::size_t value = id == em_exlimittext ? std::size_t(l) : std::size_t(w);
            limit = value ? value : 0x10000;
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
            if (const auto at = custom_break(host, p, Word(w))) return *at;
            switch (Word(w)) {
            case 0: case 6: return word_left(p);              // WB_LEFT, WB_LEFTBREAK
            case 1: case 7: {                                 // WB_RIGHT, WB_RIGHTBREAK
                std::size_t q = p;
                while (q < doc.size() && Document::word_char(doc.text[q])) ++q;
                return q;
            }
            case 4: return word_left(p);                      // WB_MOVEWORDLEFT
            case 5: return word_right(p);                     // WB_MOVEWORDRIGHT
            case 2: {                                         // WB_ISDELIMITER
                if (p >= doc.size()) return 0;
                const auto ch = doc.text[p];
                return ch == u' ' || ch == 0xf020 || (ch > u' ' && ch < 0x7f && !Document::word_char(ch));
            }
            case 3: return p < doc.size() && doc.text[p] == u' ' ? 1 : 0;       // WB_CLASSIFY (WBF_ISWHITE)
            default: return 0;
            }
        }
        case em_setwordbreakproc: word_break = l; return 0;
        case em_getwordbreakproc: return word_break;
        case em_setwordbreakprocex: return 0;
        case em_getwordbreakprocex: return 0;
        case em_autourldetect: {
            if (w > (version5 ? 0x7fu : 1u)) return Va(0x80070057u);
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
            const Word mode = Word(w);
            for (const Word pair : {3u, 12u, 48u}) if ((mode & pair) == pair) return Va(0x80070057u);
            if (doc.size()) return Va(0x8000ffffu);  // E_UNEXPECTED: only an empty control changes mode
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
        case em_setolecallback: {
            if (!host.services) return 0;
            if (l) host.services->method(host.call, l, 1);
            if (const Va previous = std::exchange(ole_callback, l)) host.services->method(host.call, previous, 2);
            return 1;
        }
        case em_getoleinterface:
            if (!l) return 0;
            m.write<Va>(l, 0);
            if (!host.services) return 0;
            m.write<Va>(l, host.services->ole_interface(host.call, shared_from_this()));
            return 1;
        case em_canpaste:
            return !read_only() && host.services && host.services->can_paste(host.call, !(text_mode & 1), Word(w));
        case em_pastespecial: paste(host, Word(w)); return 0;
        case em_requestresize: request_resize(host); return 0;
        case em_showscrollbar: {
            const Word bit = w == 1 ? ws_vscroll : w == 0 ? ws_hscroll : 0;
            if (l) { host.style |= bit; bars |= bit; }
            else host.style &= ~bit;
            style = host.style;
            return 0;
        }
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
            const std::int64_t n = std::int32_t(w), d = std::int32_t(l);
            // Zero for both turns zoom off; otherwise 1/64 < ratio < 64.
            if ((n || d) && (n <= 0 || d <= 0 || n >= 64 * d || n * 64 <= d)) return 0;
            zoom_numerator = Word(n);
            zoom_denominator = Word(d);
            layout_valid = false;
            needs_paint = true;
            clamp_scroll(host);
            return 1;
        }
        case em_setfontsize: {
            const int delta = int(std::int32_t(w));
            if (read_only() || (text_mode & 1)) return 0;
            if (start() == end()) {
                auto f = insertion_format();
                f.height = step_size(f.height, delta);
                insertion = f;
                return 1;
            }
            auto change = doc.snapshot(start(), end());
            for (std::size_t i = start(); i < end(); ++i) {
                auto f = char_at(i);
                f.height = step_size(f.height, delta);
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
            if (line < 0) line = long(line_of(start()));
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
            // The last line ends in the final paragraph mark.
            if (line.next == line.end && line.end == doc.size()) text += legacy ? u"\r\n" : u"\r";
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
            update_scrollbars(host, true);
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
                const auto p = std::min(std::size_t(std::max<std::int64_t>(0, std::int32_t(l))), doc.size());
                const auto [x, y] = point_of(host, p);
                const std::int32_t point[2]{x, y};
                m.write(w, point);
                return 0;
            }
            const auto p = std::min(std::size_t(w), doc.size());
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
                format_rect = {r[0], r[1], r[2], r[3]};
                // The default mode stays within the client area. Despite the
                // documentation, wParam 1 does not make it relative.
                if (!w) {
                    const auto& all = host.area;
                    format_rect = {std::max(all.left, format_rect.left), std::max(all.top, format_rect.top),
                                   std::min(all.right, format_rect.right), std::min(all.bottom, format_rect.bottom)};
                    if (host.client_edge) { --format_rect.left; --format_rect.top; ++format_rect.right; }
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
        case em_formatrange: return format_page(host, w != 0, l);
        case em_displayband: return display_band(host, l);
        default: return {};
        }
    }

    // EM_SETFONTSIZE moves through the sizes of a font menu, in points.
    static std::int32_t step_size(std::int32_t height, int delta) {
        const std::int64_t wanted = std::clamp<std::int64_t>(height / 20 + std::int64_t(delta), 1, 1638);
        if (!delta) return height;
        auto next = [](int size) {
            if (size < 12) return size + 1;
            if (size < 28) return (size / 2 + 1) * 2;
            for (const int step : {28, 36, 48, 72, 80}) if (size < step) return step;
            return (size / 10 + 1) * 10;
        };
        int lower = 1;
        while (lower < wanted && next(lower) <= wanted) lower = next(lower);
        const int size = delta > 0 && lower < wanted ? next(lower) : lower;
        return std::min(size, 1638) * 20;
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

} // namespace transmute::win64::richedit
