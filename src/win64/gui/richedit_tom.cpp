// The Text Object Model: ITextDocument, ITextRange, ITextSelection,
// ITextFont and ITextPara over the RichEdit document. Written from the
// interface descriptions on Microsoft Learn:
// https://learn.microsoft.com/windows/win32/controls/text-object-model
// https://learn.microsoft.com/windows/win32/api/tom/

#include "win64/gui/richedit_objects.hpp"

#include <cmath>

namespace transmute::win64::richedit {
namespace {

// ------------------------------------------------------------ text units

enum class Class { space, word, punctuation, mark };
Class classify(char16_t c) {
    if (c == u'\r' || c == u'\n') return Class::mark;
    if (c == u' ' || c == u'\t' || c == 0xa0) return Class::space;
    return Document::word_char(c) ? Class::word : Class::punctuation;
}

// Unit starts in a story of size()+1 positions (the last holds the final
// paragraph mark).
struct Units {
    Text& text;
    Host* host;                               // for lines
    std::size_t last;                         // the position after the final mark

    explicit Units(Text& t, Host* h) : text(t), host(h), last(t.doc.size() + 1) {}

    char16_t at(std::size_t p) const { return p < text.doc.size() ? text.doc.text[p] : u'\r'; }

    static bool known(std::int32_t unit) {
        return (unit >= tom::character && unit <= tom::story) || unit == tom::char_format || unit == tom::para_format ||
               unit == tom::object;
    }

    // The first unit start after p, or `last`.
    std::size_t next(std::int32_t unit, std::size_t p) const {
        if (p >= last) return last;
        switch (unit) {
        case tom::character: return p < text.doc.size() ? text.step_forward(p) : last;
        case tom::word: {
            const auto kind = classify(at(p));
            if (kind == Class::mark) return p + 1;
            while (p < text.doc.size() && classify(at(p)) == kind) ++p;
            while (p < text.doc.size() && classify(at(p)) == Class::space) ++p;
            return p;
        }
        case tom::sentence:
            for (; p < text.doc.size(); ++p) {
                if (at(p) == u'\r') return p + 1;
                if (at(p) == u'.' || at(p) == u'!' || at(p) == u'?') {
                    auto q = p + 1;
                    while (q < text.doc.size() && classify(at(q)) == Class::space) ++q;
                    if (q > p + 1 || at(q) == u'\r') return at(q) == u'\r' ? q + 1 : q;
                }
            }
            return last;
        case tom::paragraph: {
            const auto e = text.doc.paragraph_end(p);
            return e < text.doc.size() ? e + text.doc.mark_length(e) : last;
        }
        case tom::line: {
            text.layout(*host);
            const auto n = text.line_of(std::min(p, text.doc.size())) + 1;
            return n < text.lines.size() ? text.lines[n].start : last;
        }
        case tom::char_format: {
            if (p >= text.doc.size()) return last;
            const auto format = text.doc.chars[p];
            while (p < text.doc.size() && text.doc.chars[p] == format) ++p;
            return p < text.doc.size() ? p : last;
        }
        case tom::para_format: {
            const auto format = text.doc.para_at(p);
            while (p < last && text.doc.para_at(std::min(p, text.doc.size())) == format) p = next(tom::paragraph, p);
            return p;
        }
        case tom::object:
            for (++p; p < text.doc.size(); ++p) if (text.char_at(p).object) return p;
            return last;
        default: return last;
        }
    }

    // The start of the unit that contains p.
    std::size_t start(std::int32_t unit, std::size_t p) const {
        if (unit == tom::character) return p;
        if (unit == tom::story) return 0;
        if (unit == tom::paragraph) return text.doc.paragraph_start(std::min(p, text.doc.size()));
        if (unit == tom::line) {
            text.layout(*host);
            return text.lines[text.line_of(std::min(p, text.doc.size()))].start;
        }
        // Units of the other kinds never cross paragraphs, except formats
        // and objects, which are scanned from the beginning.
        std::size_t q = unit == tom::word || unit == tom::sentence ? text.doc.paragraph_start(std::min(p, text.doc.size())) : 0;
        for (;;) {
            const auto n = next(unit, q);
            if (n > p || n >= last) return q;
            q = n;
        }
    }

    std::size_t previous(std::int32_t unit, std::size_t p) const {
        if (!p) return 0;
        return unit == tom::character ? (p > text.doc.size() ? text.doc.size() : text.step_back(p)) : start(unit, p - 1);
    }

    // Moves p by count units; returns the number of units moved.
    std::int32_t move(std::int32_t unit, std::int32_t count, std::size_t& p, std::size_t limit) const {
        std::int32_t moved = 0;
        while (moved < count) {
            const auto n = std::min(next(unit, p), limit);
            if (n == p) break;
            p = n;
            ++moved;
        }
        while (moved > count) {
            const auto n = previous(unit, p);
            if (n == p) break;
            p = n;
            --moved;
        }
        return moved;
    }
};

// The characters named by a VARIANT for MoveWhile and MoveUntil: a string
// or one of the C1/C2 character class constants.
struct Characters {
    std::u16string set;
    std::int32_t flags{};
    bool contains(char16_t c) const {
        if (!flags) return set.find(c) != set.npos;
        const bool digit = c >= u'0' && c <= u'9';
        const bool lower = (c >= u'a' && c <= u'z') || (c >= 0xdf && c != 0xf7 && c < 0x100);
        const bool upper = (c >= u'A' && c <= u'Z') || (c >= 0xc0 && c < 0xdf && c != 0xd7);
        const bool space = c == u' ' || (c >= 9 && c <= 13) || c == 0xa0;
        const bool blank = c == u' ' || c == u'\t' || c == 0xa0;
        const bool punct = c > 32 && c < 127 && !digit && !lower && !upper;
        return ((flags & 1) && upper) || ((flags & 2) && lower) || ((flags & 4) && digit) || ((flags & 8) && space) ||
               ((flags & 16) && punct) || ((flags & 32) && c < 32) || ((flags & 64) && blank) ||
               ((flags & 256) && (upper || lower));
    }
};

// ------------------------------------------------------------------ fonts

enum FontProperty {
    font_style, all_caps, animation, back_color, bold, emboss, fore_color, hidden, engrave, italic, kerning, language,
    name, outline, position, is_protected, shadow, size, small_caps, spacing, strike, subscript, superscript, underline,
    weight, font_properties
};

bool in_points(int property) {
    return property == kerning || property == position || property == size || property == spacing;
}

Word effect_of(int property) {
    switch (property) {
    case all_caps: return cfm_allcaps;
    case bold: return cfm_bold;
    case emboss: return cfm_emboss;
    case hidden: return cfm_hidden;
    case engrave: return cfm_imprint;
    case italic: return cfm_italic;
    case outline: return cfm_outline;
    case is_protected: return cfm_protected;
    case shadow: return cfm_shadow;
    case small_caps: return cfm_smallcaps;
    case strike: return cfm_strikeout;
    case subscript: return cfe_subscript;
    case superscript: return cfe_superscript;
    default: return 0;
    }
}

Value font_value(const CharFormat& f, int property) {
    Value v;
    if (const Word effect = effect_of(property)) { v.number = f.effects & effect ? tom::yes : tom::no; return v; }
    switch (property) {
    case font_style: v.number = f.style; break;
    case animation: v.number = f.animation; break;
    case back_color: v.number = f.effects & cfe_autobackcolor ? std::int32_t(tom::auto_color) : std::int32_t(f.back); break;
    case fore_color: v.number = f.effects & cfe_autocolor ? std::int32_t(tom::auto_color) : std::int32_t(f.color); break;
    case kerning: v.points = f.kerning / 20.0f; break;
    case language: v.number = std::int32_t(f.lcid); break;
    case name: v.name = f.face; v.number = 0; break;
    case position: v.points = f.offset / 20.0f; break;
    case size: v.points = f.height / 20.0f; break;
    case spacing: v.points = f.spacing / 20.0f; break;
    case underline: v.number = f.effects & cfm_underline ? std::max<int>(1, f.underline_type) : 0; break;
    case weight: v.number = f.weight; break;
    default: break;
    }
    return v;
}

void apply_font(CharFormat& f, int property, const Value& v) {
    const int twips = int(std::lround(v.points * 20));
    if (const Word effect = effect_of(property)) {
        const bool on = v.number == tom::toggle ? !(f.effects & effect) : v.number != 0;
        f.effects = on ? f.effects | effect : f.effects & ~effect;
        if (on && property == subscript) f.effects &= ~Word(cfe_superscript);
        if (on && property == superscript) f.effects &= ~Word(cfe_subscript);
        if (property == bold) f.weight = on ? 700 : 400;
        return;
    }
    switch (property) {
    case font_style: f.style = std::int16_t(v.number); break;
    case animation: f.animation = std::uint8_t(v.number); break;
    case back_color:
        if (v.number == tom::auto_color) f.effects |= cfe_autobackcolor;
        else { f.effects &= ~cfe_autobackcolor; f.back = Word(v.number) & 0xffffff; }
        break;
    case fore_color:
        if (v.number == tom::auto_color) f.effects |= cfe_autocolor;
        else { f.effects &= ~cfe_autocolor; f.color = Word(v.number) & 0xffffff; }
        break;
    case kerning: f.kerning = std::uint16_t(twips); break;
    case language: f.lcid = Word(v.number); break;
    case name: f.face = v.name.substr(0, 31); break;
    case position: f.offset = twips; break;
    case size: f.height = std::max(1, twips); break;
    case spacing: f.spacing = std::int16_t(twips); break;
    case underline: {
        const auto on = v.number == tom::toggle ? !(f.effects & cfm_underline) : v.number != 0;
        f.effects = on ? f.effects | cfm_underline : f.effects & ~cfm_underline;
        f.underline_type = on && v.number > 0 ? std::uint8_t(v.number) : on ? 1 : 0;
        break;
    }
    case weight:
        f.weight = std::uint16_t(v.number);
        f.effects = f.weight >= 551 ? f.effects | cfm_bold : f.effects & ~cfm_bold;
        break;
    default: break;
    }
}

bool valid_font(int property, const Value& v) {
    if (property == size) return v.points > 0;
    if (in_points(property) || property == name) return true;
    if (effect_of(property)) return v.number == tom::yes || v.number == tom::no || v.number == tom::toggle;
    if (property == back_color || property == fore_color)
        return v.number == tom::auto_color || (v.number >= 0 && v.number <= 0xffffff) || (Word(v.number) >> 24) == 1;
    if (property == underline) return v.number == tom::yes || v.number == tom::toggle || (v.number >= 0 && v.number <= 0xff);
    if (property == animation) return v.number >= 0 && v.number <= 8;
    if (property == weight) return v.number >= 0 && v.number <= 900;
    return true;
}

bool undefined(int property, const Value& v, bool points) {
    if (property < 0) return false;
    return points ? v.points == float(tom::undefined) : v.number == tom::undefined;
}

bool same(const Value& a, const Value& b) { return a.number == b.number && a.points == b.points && a.name == b.name; }

// ------------------------------------------------------------- paragraphs

enum ParaProperty {
    para_style, alignment, hyphenation, first_indent, keep_together, keep_with_next, left_indent, line_spacing, line_rule,
    list_alignment, list_level, list_start, list_tab, list_type, no_line_number, page_break, right_indent, space_after,
    space_before, widow_control, para_properties
};

bool para_points(int property) {
    return property == first_indent || property == left_indent || property == line_spacing || property == list_tab ||
           property == right_indent || property == space_after || property == space_before;
}

Word para_effect(int property) {
    switch (property) {                       // PFE_*
    case keep_together: return 2;
    case keep_with_next: return 4;
    case page_break: return 8;
    case no_line_number: return 0x10;
    case widow_control: return 0x20;          // stored inverted
    case hyphenation: return 0x40;            // stored inverted
    default: return 0;
    }
}

Value para_value(const ParaFormat& p, int property) {
    Value v;
    if (const Word effect = para_effect(property)) {
        const bool inverted = property == widow_control || property == hyphenation;
        v.number = ((p.effects & effect) != 0) != inverted ? tom::yes : tom::no;
        return v;
    }
    switch (property) {
    case para_style: v.number = p.style ? p.style : -1; break;
    case alignment: v.number = p.alignment == 2 ? 2 : p.alignment == 3 ? 1 : p.alignment == 4 ? 3 : 0; break;
    // PARAFORMAT keeps the first line's indent and the offset of the rest.
    case left_indent: v.points = (p.start + p.offset) / 20.0f; break;
    case first_indent: v.points = -p.offset / 20.0f; break;
    case line_spacing: v.points = p.rule == 5 ? p.line / 20.0f : p.line / 20.0f; break;
    case line_rule: v.number = p.rule; break;
    case list_alignment: v.number = p.numbering_style & 3; break;
    case list_level: v.number = p.numbering ? 1 : 0; break;
    case list_start: v.number = p.numbering_start; break;
    case list_tab: v.points = p.numbering_tab / 20.0f; break;
    case list_type: v.number = p.numbering; break;
    case right_indent: v.points = p.right / 20.0f; break;
    case space_after: v.points = p.after / 20.0f; break;
    case space_before: v.points = p.before / 20.0f; break;
    default: break;
    }
    return v;
}

void apply_para(ParaFormat& p, int property, const Value& v) {
    const int twips = int(std::lround(v.points * 20));
    if (const Word effect = para_effect(property)) {
        const bool inverted = property == widow_control || property == hyphenation;
        const bool now = ((p.effects & effect) != 0) != inverted;
        const bool on = v.number == tom::toggle ? !now : v.number != 0;
        p.effects = std::uint16_t(on != inverted ? p.effects | effect : p.effects & ~effect);
        return;
    }
    switch (property) {
    case para_style: p.style = std::int16_t(v.number); break;
    case alignment: p.alignment = v.number == 1 ? 3 : v.number == 2 ? 2 : v.number == 3 ? 4 : 1; break;
    case list_alignment: p.numbering_style = std::uint16_t((p.numbering_style & ~3) | (v.number & 3)); break;
    case list_start: p.numbering_start = std::uint16_t(v.number); break;
    case list_tab: p.numbering_tab = std::uint16_t(twips); break;
    case list_type: p.numbering = std::uint16_t(v.number); break;
    case right_indent: p.right = twips; break;
    case space_after: p.after = twips; break;
    case space_before: p.before = twips; break;
    default: break;
    }
}

} // namespace

// ------------------------------------------------------------------ ranges

std::pair<std::size_t, std::size_t> Services::Impl::bounds(const Node& node) {
    if (node.kind == Node::Kind::selection) return {node.text->selection_start(), node.text->selection_end()};
    const auto last = node.text->story_end();
    return {std::min(node.span.start, last), std::min(node.span.end, last)};
}

// Clamps to the story, orders the ends and keeps an insertion point before
// the final paragraph mark. Returns whether anything moved.
bool Services::Impl::set_bounds(Node& node, std::int64_t from, std::int64_t to) {
    auto& text = *node.text;
    const std::int64_t size = std::int64_t(text.doc.size()), last = std::int64_t(text.story_end());
    from = std::clamp<std::int64_t>(from, 0, last);
    to = std::clamp<std::int64_t>(to, 0, last);
    if (from > to) std::swap(from, to);
    if (from == to) from = to = std::min(from, size);
    const auto before = bounds(node);
    if (node.kind == Node::Kind::selection) {
        text.anchor = std::size_t(from);
        text.caret = std::size_t(to);
        text.insertion.reset();
        text.grouping = false;
        text.needs_paint = true;
    } else node.span = {std::size_t(from), std::size_t(to)};
    return before != bounds(node);
}

Ref Services::Impl::range_object(Call& c, const std::shared_ptr<Text>& text, std::size_t from, std::size_t to) {
    const auto node = create(c, Node::Kind::range, {Table::range}, text);
    text->doc.spans.push_back(&node->span);
    set_bounds(*node, std::int64_t(from), std::int64_t(to));
    return node;
}

Va Services::Impl::selection_object(Call& c, const std::shared_ptr<Text>& text) {
    if (!text->com_selection)                 // the control keeps the first reference
        text->com_selection = create(c, Node::Kind::selection, {Table::selection}, text)->base;
    ++find(text->com_selection)->refs;
    return text->com_selection;
}

Word Services::Impl::range(Call& c, const Ref& node, unsigned slot) {
    auto& text = *node->text;
    auto& m = c.memory;
    if (text.detached) {
        // Every method reports the lost document, with cleared outputs
        // where the caller could otherwise use garbage.
        if ((slot == 7 || slot == 18 || slot == 20) && c.arg(1)) m.write<Va>(c.arg(1), 0);
        if ((slot == 29 || slot == 30 || slot == 31) && c.arg(2)) m.write<Word>(c.arg(2), 0);
        if ((slot == 19 || slot == 21) && !c.arg(1)) return hr::invalid;
        return hr::released;
    }
    const auto [from, to] = bounds(*node);
    const bool is_selection = node->kind == Node::Kind::selection;
    auto number = [&](Va out, std::int64_t value) -> Word {
        if (!out) return hr::invalid;
        m.write<std::int32_t>(out, std::int32_t(value));
        return hr::ok;
    };
    auto moved = [&](bool changed) -> Word { return changed ? hr::ok : hr::no; };
    // The selection's movements notify and scroll like EM_SETSEL.
    auto place = [&](std::int64_t a, std::int64_t b) -> bool {
        const bool changed = set_bounds(*node, a, b);
        if (changed && is_selection)
            visit(c, text, [&](Host& host) -> Word { text.selection_changed(host); return hr::ok; });
        return changed;
    };
    auto delta = [&](Va out, std::int32_t value, bool changed) -> Word {
        if (out) m.write<std::int32_t>(out, value);
        return changed ? hr::ok : hr::no;
    };
    auto replace = [&, from = from, to = to](std::u16string_view content, int kind) -> Word {
        return visit(c, text, [&](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            const auto a = std::min(from, text.doc.size()), b = std::min(to, text.doc.size());
            if (is_selection) {
                text.replace_selection(content, true, kind, false, &host);
                if (!content.empty()) { text.anchor = a; }
            } else {
                const auto before = text.doc.size();
                text.edit_range(host, a, b, content, kind);
                node->span = {a, a + (text.doc.size() + (b - a)) - before};
            }
            text.after_change(host, true);
            return hr::ok;
        });
    };
    switch (slot) {
    case 7: { // GetText
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        if (from == to) return hr::ok;
        auto content = text.doc.range(from, to);
        if (to > text.doc.size()) content.push_back(u'\r');
        m.write(c.arg(1), bstr(c, content));
        return hr::ok;
    }
    case 8: return replace(string(c, c.arg(1)), 0);
    case 9: return number(c.arg(1), from < text.doc.size() ? text.doc.text[from] : u'\r');
    case 10: { // SetChar
        const char16_t value = char16_t(c.arg(1));
        return visit(c, text, [&, from = from](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            if (from >= text.doc.size()) return hr::no;
            text.edit_range(host, from, from + 1, std::u16string_view(&value, 1), 0, text.char_at(from));
            text.after_change(host, true);
            return hr::ok;
        });
    }
    case 11: // GetDuplicate
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        m.write(c.arg(1), range_object(c, node->text, from, to)->base);
        return hr::ok;
    case 12: // GetFormattedText
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        m.write(c.arg(1), range_object(c, node->text, from, to)->base);
        return hr::ok;
    case 13: { // SetFormattedText
        const auto other = find(c.arg(1));
        if (!other || (other->kind != Node::Kind::range && other->kind != Node::Kind::selection)) return hr::invalid;
        if (other->text->detached) return hr::released;
        const auto source = bounds(*other);
        const auto stream = rtf::write(other->text->doc, source.first, std::min(source.second, other->text->doc.size()),
                                       other->text->default_format);
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            Span kept{text.anchor, text.caret};
            text.doc.spans.push_back(&kept);
            text.anchor = from;
            text.caret = to;
            text.insert_stream(stream, 0);
            node->span = {std::min(from, text.doc.size()), text.caret};
            std::erase(text.doc.spans, &kept);
            if (!is_selection) { text.anchor = kept.start; text.caret = kept.end; }
            else text.anchor = node->span.start;
            text.after_change(host, true);
            return hr::ok;
        });
    }
    case 14: return number(c.arg(1), std::int64_t(from));
    case 15: { // SetStart
        const auto at = std::clamp<std::int64_t>(std::int32_t(c.arg(1)), 0, std::int64_t(text.doc.size()));
        return moved(place(at, std::max<std::int64_t>(at, std::int64_t(to))));
    }
    case 16: return number(c.arg(1), std::int64_t(to));
    case 17: { // SetEnd
        const auto at = std::clamp<std::int64_t>(std::int32_t(c.arg(1)), 0, std::int64_t(text.story_end()));
        return moved(place(std::min<std::int64_t>(at, std::int64_t(from)), at));
    }
    case 18: case 20: { // GetFont, GetPara
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        const bool is_font = slot == 18;
        const auto object = create(c, is_font ? Node::Kind::font : Node::Kind::para,
                                   {is_font ? Table::font : Table::para}, node->text);
        object->source = node;
        ++node->refs;
        m.write(c.arg(1), object->base);
        return hr::ok;
    }
    case 19: case 21: { // SetFont, SetPara: copy every defined property
        const auto other = find(c.arg(1));
        const bool is_font = slot == 19;
        if (!other || other->kind != (is_font ? Node::Kind::font : Node::Kind::para)) return hr::invalid;
        const auto target = create(c, other->kind, {is_font ? Table::font : Table::para}, node->text);
        target->source = node;
        ++node->refs;
        Word result = hr::ok;
        // Read all values first: source and target may be the same range.
        const Va copy = allocate(c, 8);
        result = Word(self.method(c, c.arg(1), 7, {copy}));   // GetDuplicate
        if (!result) {
            const Va duplicate = m.read<Va>(copy);
            result = Word(self.method(c, target->base, 8, {duplicate}));
            self.method(c, duplicate, 2);
        }
        free(c, copy);
        drop(c, target);
        return result;
    }
    case 22: return number(c.arg(1), std::int64_t(text.doc.size() + 1));
    case 23: return number(c.arg(1), 0);      // tomUnknownStory
    case 24: { // Collapse: tomEnd (0) to the end, anything else to the start
        if (from == to) return hr::no;
        const auto at = std::int64_t(std::int32_t(c.arg(1)) == 0 ? to : from);
        place(at, at);
        return hr::ok;
    }
    case 25: { // Expand(unit, delta)
        const auto unit = std::int32_t(c.arg(1));
        const Va out = c.arg(2);
        if (out) m.write<Word>(out, 0);
        if (!Units::known(unit)) return hr::not_implemented;
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            const Units units(text, &host);
            const auto a = units.start(unit, std::min(from, text.doc.size()));
            // An end on a unit boundary already covers whole units.
            const auto b = from == to || units.start(unit, to) != to ? units.next(unit, to) : to;
            const bool changed = set_bounds(*node, std::int64_t(a), std::int64_t(b));
            const auto now = bounds(*node);
            if (is_selection) text.selection_changed(host);
            return delta(out, std::int32_t((now.second - now.first) - (to - from)), changed);
        });
    }
    case 26: { // GetIndex: the 1-based number of the unit at the start
        const auto unit = std::int32_t(c.arg(1));
        const Va out = c.arg(2);
        if (!out) return hr::invalid;
        if (!Units::known(unit)) return hr::not_implemented;
        return visit(c, text, [&, from = from](Host& host) -> Word {
            const Units units(text, &host);
            std::int32_t n = 1;
            for (std::size_t p = units.next(unit, 0); p <= from && p < units.last; p = units.next(unit, p)) ++n;
            return number(out, n);
        });
    }
    case 27: { // SetIndex(unit, index, extend)
        const auto unit = std::int32_t(c.arg(1)), index = std::int32_t(c.arg(2)), extend = std::int32_t(c.arg(3));
        if (!Units::known(unit)) return hr::not_implemented;
        if (!index) return hr::invalid;
        return visit(c, text, [&, to = to](Host& host) -> Word {
            const Units units(text, &host);
            std::size_t p = 0;
            if (index > 0) { if (units.move(unit, index - 1, p, text.doc.size()) != index - 1) return hr::invalid; }
            else { p = units.last; if (units.move(unit, index, p, units.last) != index) return hr::invalid; }
            const auto end = extend ? std::max(p, to) : units.next(unit, p);
            set_bounds(*node, std::int64_t(p), std::int64_t(extend == 0 ? p : end));
            if (is_selection) text.selection_changed(host);
            return hr::ok;
        });
    }
    case 28: return moved(place(std::int32_t(c.arg(1)), std::int32_t(c.arg(2))));
    case 29: case 30: case 31: { // InRange, InStory, IsEqual
        const Va out = c.arg(2);
        if (out) m.write<Word>(out, 0);
        const auto other = find(c.arg(1));
        if (!other || (other->kind != Node::Kind::range && other->kind != Node::Kind::selection)) return hr::no;
        if (other->text != node->text) return hr::no;
        const auto [a, b] = bounds(*other);
        bool result = slot == 30;
        // A selection equals only itself, wherever ranges may be.
        if (slot != 30 && (is_selection || other->kind == Node::Kind::selection)) {
            result = other == node || (slot == 29 && is_selection == false && a <= from && to <= b);
            if (slot == 29 && is_selection && other != node) result = false;
        } else if (slot == 29) result = a <= from && to <= b;
        else if (slot == 31) result = a == from && b == to;
        if (out) m.write<std::int32_t>(out, result ? tom::yes : tom::no);
        return result ? hr::ok : hr::no;
    }
    case 32: // Select
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            text.anchor = from;
            text.caret = to;
            text.insertion.reset();
            text.grouping = false;
            text.needs_paint = true;
            text.show_caret(host);
            text.selection_changed(host);
            return hr::ok;
        });
    case 33: case 34: { // StartOf, EndOf(unit, extend, delta)
        const auto unit = std::int32_t(c.arg(1));
        const bool extend = Word(c.arg(2)) != 0;
        const Va out = c.arg(3);
        if (out) m.write<Word>(out, 0);
        if (!Units::known(unit)) return hr::not_implemented;
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            const Units units(text, &host);
            std::int64_t a = std::int64_t(from), b = std::int64_t(to), change = 0;
            if (slot == 33) {
                const auto at = std::int64_t(units.start(unit, from));
                change = at - a;
                a = at;
                if (!extend) { if (b != a && !change) change = unit == tom::character ? -1 : a - b; b = a; }
            } else {
                const auto at = unit == tom::character ? std::int64_t(std::max<std::size_t>(to, 1)) :
                                std::int64_t(to && units.start(unit, to) == to && from != to ? to : units.next(unit, to));
                change = at - b;
                b = at;
                if (!extend) { if (a != b && !change) change = 1; a = b; }
            }
            const bool changed = set_bounds(*node, a, b);
            if (is_selection) text.selection_changed(host);
            return delta(out, changed ? std::int32_t(change) : 0, changed);
        });
    }
    case 35: case 36: case 37: { // Move, MoveStart, MoveEnd(unit, count, delta)
        const auto unit = std::int32_t(c.arg(1));
        auto count = std::int32_t(c.arg(2));
        const Va out = c.arg(3);
        if (out) m.write<Word>(out, 0);
        if (!Units::known(unit)) return hr::not_implemented;
        if (!count) return hr::no;
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            const Units units(text, &host);
            auto a = from, b = to;
            std::int32_t done = 0;
            if (slot == 35) {
                // Collapsing a nondegenerate range is the first unit.
                if (a != b) {
                    done = count > 0 ? 1 : -1;
                    a = b = std::min(count > 0 ? b : a, text.doc.size());
                    count -= done;
                }
                done += units.move(unit, count, a, text.doc.size());
                b = a;
            } else if (slot == 36) {
                done = units.move(unit, count, a, text.doc.size());
                b = std::max(a, b);
            } else {
                done = units.move(unit, count, b, text.story_end());
                a = std::min(a, b);
            }
            set_bounds(*node, std::int64_t(a), std::int64_t(b));
            if (is_selection) text.selection_changed(host);
            return delta(out, done, done != 0);
        });
    }
    case 38: case 39: case 40: case 41: case 42: case 43: { // Move[Start|End]While/Until(chars, count, delta)
        const Va variant = c.arg(1), out = c.arg(3);
        const auto count = std::int32_t(c.arg(2));
        if (out) m.write<Word>(out, 0);
        if (!variant) return hr::invalid;
        Characters set;
        const auto vt = m.read<std::uint16_t>(variant);
        if (vt == 8) set.set = string(c, m.read<Va>(variant + 8));
        else if (vt == 3 || vt == 2) set.flags = vt == 3 ? m.read<std::int32_t>(variant + 8) : m.read<std::int16_t>(variant + 8);
        else return hr::invalid;
        const bool until = slot >= 41;
        const int which = int(slot - 38) % 3;  // 0 both, 1 start, 2 end
        auto a = from, b = to;
        auto p = which == 1 ? a : which == 2 ? b : count < 0 ? a : b;
        const auto origin = p;
        std::int32_t steps = 0;
        bool found = false;
        const auto limit = which == 2 ? text.story_end() : text.doc.size();
        while (steps != count) {
            if (count > 0 ? p >= limit : p == 0) break;
            const auto at = count > 0 ? p : p - 1;
            const bool member = set.contains(at < text.doc.size() ? text.doc.text[at] : u'\r');
            if (member == until) { found = true; break; }
            p += count > 0 ? 1 : -1;
            steps += count > 0 ? 1 : -1;
        }
        // MoveUntil passes over nothing unless one of the characters occurs.
        if (until && !found) return hr::no;
        if (p == origin && !(until && found)) return hr::no;
        if (which == 0) a = b = p;
        else if (which == 1) { a = p; b = std::max(a, b); }
        else { b = p; a = std::min(a, b); }
        place(std::int64_t(a), std::int64_t(b));
        return delta(out, until ? steps + (count > 0 ? 1 : -1) : steps, true);
    }
    case 44: case 45: case 46: { // FindText, FindTextStart, FindTextEnd(text, count, flags, length)
        const auto needle = string(c, c.arg(1));
        const auto count = std::int32_t(c.arg(2));
        const Word flags = Word(c.arg(3));
        const Va out = c.arg(4);
        if (out) m.write<Word>(out, 0);
        if (needle.empty()) return hr::invalid;
        const auto length = std::int64_t(text.doc.size());
        std::int64_t low, high;
        const auto a = std::int64_t(from), b = std::int64_t(to);
        const Word options = (flags & 2 ? 2 : 0) | (flags & 4 ? 4 : 0);
        std::size_t end{};
        long at = -1;
        // An existing match does not find itself again.
        std::size_t self_end{};
        const bool matched = b > a && text.doc.find(needle, long(a), long(b), options | 1, self_end) == long(a) &&
                             std::int64_t(self_end) == b;
        if (count > 0) {
            low = slot == 46 ? b : matched ? b : a;
            high = std::min<std::int64_t>(length, low + count);
            at = text.doc.find(needle, long(low), long(high), options | 1, end);
        } else if (count < 0) {
            high = slot == 45 ? a : matched ? a : b;
            low = std::max<std::int64_t>(0, high + count);
            at = text.doc.find(needle, long(high), long(low), options, end);
        } else if (a != b) at = text.doc.find(needle, long(a), long(b), options | 1, end);
        else at = text.doc.find(needle, long(a), -1, options | 1, end);
        if (at < 0) return hr::no;
        if (slot == 44) place(at, std::int64_t(end));
        else if (slot == 45) place(at, std::max<std::int64_t>(at, b));
        else place(std::min<std::int64_t>(a, std::int64_t(end)), std::int64_t(end));
        if (out) m.write<std::int32_t>(out, std::int32_t(needle.size()));
        return hr::ok;
    }
    case 47: { // Delete(unit, count, delta)
        const auto unit = std::int32_t(c.arg(1)), count = std::int32_t(c.arg(2));
        const Va out = c.arg(3);
        if (out) m.write<Word>(out, 0);
        if (count && !Units::known(unit)) return hr::not_implemented;
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            auto a = std::min(from, text.doc.size()), b = std::min(to, text.doc.size());
            std::int32_t done = 0;
            if (a != b) done = count < 0 ? -1 : 1; // deleting the range is the first unit
            const Units units(text, &host);
            if (count > done && count > 0) done += units.move(unit, count - done, b, text.doc.size());
            if (count < 0 && count < done) done += units.move(unit, count - done, a, text.doc.size());
            if (a == b) return delta(out, 0, false);
            text.edit_range(host, a, b, u"", 2);
            set_bounds(*node, std::int64_t(a), std::int64_t(a));
            text.after_change(host, true);
            return delta(out, done, true);
        });
    }
    case 48: case 49: { // Cut, Copy(VARIANT* out)
        // Copying an insertion point copies the whole story.
        const bool all = slot == 49 && from == to;
        const auto a = all ? 0 : std::min(from, text.doc.size()), b = all ? text.doc.size() : std::min(to, text.doc.size());
        if (slot == 48 && text.read_only()) return hr::denied;
        if (slot == 48 && from == to) return hr::no;
        if (const Va out = c.arg(1)) {
            const auto type = m.read<std::uint16_t>(out);
            const Va object = data_object(c, text, a, b);
            if (type == (13 | 0x4000)) m.write(m.read<Va>(out + 8), object); // VT_UNKNOWN | VT_BYREF
            else { m.write<Va>(out, 13); m.write(out + 8, object); }
        } else {
            const auto rich = text.text_mode & 1 ? std::string{} : rtf::write(text.doc, a, b, text.default_format,
                                                                                             !all && to > text.doc.size());
            const auto plain = text.plain(a, b, !text.legacy);
            const auto result = visit(c, text, [&](Host& host) -> Word {
                return self.copy(c, host.hwnd, plain, rich) ? hr::ok : hr::fail;
            });
            if (result) return result;
        }
        return slot == 48 ? replace({}, 4) : Word(hr::ok);
    }
    case 50: { // Paste(VARIANT* data, format)
        const auto format = Word(c.arg(2));
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            const auto data = self.paste(c, host.hwnd, format);
            if (text.detached) return hr::released;
            const bool rich = data.rtf && !(text.text_mode & 1) && rtf::detect(*data.rtf);
            if (!rich && !data.text) return hr::no;
            Span kept{text.anchor, text.caret};
            text.doc.spans.push_back(&kept);
            text.anchor = from;
            text.caret = to;
            if (rich) text.insert_stream(*data.rtf, 5);
            else text.replace_selection(*data.text, true, 5, false, &host);
            const auto end = text.caret;
            std::erase(text.doc.spans, &kept);
            if (!is_selection) { text.anchor = kept.start; text.caret = kept.end; }
            set_bounds(*node, std::int64_t(end), std::int64_t(end));
            text.after_change(host, true);
            return hr::ok;
        });
    }
    case 51: { // CanPaste(data, format, value)
        const bool can = !text.read_only() && self.can_paste(c, !(text.text_mode & 1), Word(c.arg(2)));
        if (c.arg(3)) m.write<std::int32_t>(c.arg(3), can ? tom::yes : tom::no);
        return can ? hr::ok : hr::no;
    }
    case 52: { // CanEdit
        bool can = !text.read_only();
        for (auto p = from; can && p < std::min(to, text.doc.size()); ++p)
            can = !(text.char_at(p).effects & cfm_protected);
        if (c.arg(1)) m.write<std::int32_t>(c.arg(1), can ? tom::yes : tom::no);
        return can ? hr::ok : hr::no;
    }
    case 53: { // ChangeCase: tomSentenceCase 0, lower 0x100, upper 0x200, title 2, toggle 4
        const auto type = Word(c.arg(1));
        if (type != 0 && type != 0x100 && type != 0x200 && type != 1 && type != 2 && type != 4) return hr::invalid;
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            const auto a = std::min(from, text.doc.size()), b = std::min(to, text.doc.size());
            auto lower = [](char16_t ch) { return Document::fold(ch); };
            auto upper = [](char16_t ch) {
                return (ch >= u'a' && ch <= u'z') || (ch >= 0xe0 && ch <= 0xfe && ch != 0xf7) ? char16_t(ch - 32) : ch;
            };
            auto change = text.doc.snapshot(a, b);
            bool changed = false, first = a == text.doc.paragraph_start(a);
            for (auto p = a; p < b; ++p) {
                const char16_t old = text.doc.text[p];
                char16_t value = old;
                const bool starts = p == 0 || !Document::word_char(text.doc.text[p - 1]);
                if (type == 0x100) value = lower(old);
                else if (type == 0x200 || type == 1) value = upper(old);
                else if (type == 2) value = starts ? upper(old) : lower(old);
                else if (type == 4) value = lower(old) != old ? lower(old) : upper(old);
                else if (Document::word_char(old)) { value = first ? upper(old) : lower(old); first = false; }
                if (type == 0 && (old == u'.' || old == u'!' || old == u'?' || old == u'\r')) first = true;
                changed |= value != old;
                text.doc.text[p] = value;
            }
            if (!changed) return hr::no;
            text.remember(std::move(change), 0, false);
            text.modified = true;
            text.changed();
            text.after_change(host, true);
            return hr::ok;
        });
    }
    case 54: { // GetPoint(type, x, y) in screen coordinates
        const Word type = Word(c.arg(1));
        const Va out_x = c.arg(2), out_y = c.arg(3);
        if (!out_x || !out_y) return hr::invalid;
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            const auto p = std::min(type & 32 ? from : to, text.doc.size());
            auto [x, y] = text.point_of(host, p);
            const auto& line = text.lines[text.line_of(p)];
            if ((type & 24) == 24) y += line.ascent;
            else if (type & 8) y += line.height;
            const auto r = text.text_rect(host);
            if (y + line.height <= r.top || y >= r.bottom) return hr::no;
            const Va page = host.scratch(8);
            m.write(page, std::array<std::int32_t, 2>{x, y});
            if (host.hwnd) self.system(c, "ClientToScreen", {host.hwnd, page});
            const auto point = m.read<std::array<std::int32_t, 2>>(page);
            m.write(out_x, point[0]);
            m.write(out_y, point[1]);
            return hr::ok;
        });
    }
    case 55: { // SetPoint(x, y, type, extend)
        const std::array<std::int32_t, 2> screen{std::int32_t(c.arg(1)), std::int32_t(c.arg(2))};
        const Word type = Word(c.arg(3));
        const bool extend = Word(c.arg(4)) != 0;
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            const Va page = host.scratch(8);
            m.write(page, screen);
            if (host.hwnd) self.system(c, "ScreenToClient", {host.hwnd, page});
            const auto point = m.read<std::array<std::int32_t, 2>>(page);
            const auto at = std::int64_t(text.position_at(host, point[0], point[1]));
            const bool begin = type & 32;
            set_bounds(*node, extend && !begin ? std::int64_t(from) : at, extend && begin ? std::int64_t(to) : at);
            if (is_selection) text.selection_changed(host);
            return hr::ok;
        });
    }
    case 56: { // ScrollIntoView(tomStart 32, tomEnd 0)
        const auto value = std::int32_t(c.arg(1));
        return visit(c, text, [&, from = from, to = to](Host& host) -> Word {
            text.show_position(host, std::min(value == 32 ? from : to, text.doc.size()));
            return hr::ok;
        });
    }
    case 57: { // GetEmbeddedObject
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        if (from >= text.doc.size()) return hr::no;
        const auto it = text.objects.find(text.char_at(from).object);
        if (it == text.objects.end() || !it->second.object) return hr::no;
        self.method(c, it->second.object, 1);
        m.write(c.arg(1), it->second.object);
        return hr::ok;
    }
    default: return hr::not_implemented;
    }
}

Word Services::Impl::selection(Call& c, const Ref& node, unsigned slot) {
    auto& text = *node->text;
    auto& m = c.memory;
    if (text.detached) return hr::released;
    switch (slot) {
    case 58: { // GetFlags: tomSelStartActive 1, tomSelReplace 16
        if (!c.arg(1)) return hr::invalid;
        m.write<Word>(c.arg(1), (text.caret < text.anchor ? 1 : 0) | 16);
        return hr::ok;
    }
    case 59: { // SetFlags
        const bool start_active = Word(c.arg(1)) & 1;
        if ((text.caret < text.anchor) != start_active) std::swap(text.anchor, text.caret);
        return hr::ok;
    }
    case 60: { // GetType: tomSelectionIP 1, tomSelectionNormal 2, tomSelectionInlineShape 7
        if (!c.arg(1)) return hr::invalid;
        const auto type = text.selection_type();
        m.write<Word>(c.arg(1), !type ? 1 : type == 2 ? 7 : 2);
        return hr::ok;
    }
    case 61: case 62: case 63: case 64: { // MoveLeft, MoveRight, MoveUp, MoveDown(unit, count, extend, delta)
        const auto unit = std::int32_t(c.arg(1)), count = std::int32_t(c.arg(2));
        const bool extend = Word(c.arg(3)) != 0;
        const Va out = c.arg(4);
        if (out) m.write<Word>(out, 0);
        const bool vertical = slot >= 63, forward = slot == 62 || slot == 64;
        if (vertical ? unit != tom::line && unit != tom::paragraph && unit != 7
                     : unit != tom::character && unit != tom::word) return hr::invalid;
        if (!count) return hr::no;
        return visit(c, text, [&](Host& host) -> Word {
            std::int32_t done = 0;
            const Units units(text, &host);
            const auto steps = std::abs(count);
            const bool ahead = (count > 0) == forward;
            for (; done < steps; ++done) {
                const auto at = text.position();
                std::size_t to = at;
                if (!vertical) {
                    if (!extend && text.selection_start() != text.selection_end()) {
                        text.move_caret(host, ahead ? text.end() : text.start(), false);
                        continue;
                    }
                    to = ahead ? std::min(units.next(unit, at), text.doc.size()) : units.previous(unit, at);
                } else if (unit == tom::paragraph) {
                    to = ahead ? std::min(units.next(unit, at), text.doc.size()) : units.previous(unit, at);
                } else {
                    const Word key = unit == 7 ? (ahead ? 0x22 : 0x21) : (ahead ? 0x28 : 0x26);
                    text.key_down(host, key, extend, false);
                    if (text.position() == at) break;
                    continue;
                }
                if (to == at) break;
                text.move_caret(host, to, extend);
            }
            text.selection_changed(host);
            if (out) m.write<std::int32_t>(out, done);
            return done ? hr::ok : hr::no;
        });
    }
    case 65: case 66: { // HomeKey, EndKey(unit, extend, delta)
        const auto unit = std::int32_t(c.arg(1));
        const bool extend = Word(c.arg(2)) != 0;
        const Va out = c.arg(3);
        if (out) m.write<Word>(out, 0);
        if (unit != tom::line && unit != tom::story) return hr::invalid;
        return visit(c, text, [&](Host& host) -> Word {
            const auto before = text.position();
            text.key_down(host, slot == 65 ? 0x24 : 0x23, extend, unit == tom::story);
            text.selection_changed(host);
            const auto change = std::int32_t(text.position()) - std::int32_t(before);
            if (out) m.write<std::int32_t>(out, change);
            return change ? hr::ok : hr::no;
        });
    }
    case 67: { // TypeText
        const auto content = string(c, c.arg(1));
        return visit(c, text, [&](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            if (text.replace_selection(content, true, 1, false, &host)) text.after_change(host, true);
            text.show_caret(host);
            return hr::ok;
        });
    }
    default: return hr::not_implemented;
    }
}

// -------------------------------------------------------------- ITextFont

namespace {

// Runs over a range's text for formatting. A degenerate range stands for
// the text that would be typed there.
CharFormat format_at(Text& text, const Node& range, std::size_t from) {
    if (range.kind == Node::Kind::selection) return text.insertion_format();
    if (text.doc.text.empty()) return text.default_format;
    if (from > 0 && text.doc.text[from - 1] != u'\r') return text.char_at(from - 1);
    return text.char_at(std::min(from, text.doc.size() - 1));
}

template<class Get> std::vector<Value> merged(std::size_t count, bool (*points)(int), int keep, const Get& each) {
    // `each` visits every distinct format; differing properties are undefined.
    std::vector<Value> values(count);
    bool first = true;
    each([&](auto&& value_of) {
        for (std::size_t i = 0; i < count; ++i) {
            const Value v = value_of(int(i));
            if (first) values[i] = v;
            else if (int(i) != keep && !same(values[i], v)) values[i] = Value{};
        }
        first = false;
    });
    (void)points;
    return values;
}

std::vector<Value> font_values(Text& text, const Node& range, std::pair<std::size_t, std::size_t> bounds) {
    const auto [from, end] = bounds;
    const auto to = std::min(end, text.doc.size());
    return merged(font_properties, in_points, name, [&](const auto& visit) {
        if (from >= to) {
            const auto f = from < end && !text.doc.text.empty() ? text.char_at(text.doc.size() - 1) : format_at(text, range, from);
            visit([&](int i) { return font_value(f, i); });
            return;
        }
        std::vector<bool> seen(text.doc.char_table.size());
        for (auto p = from; p < to; ++p) {
            const auto index = text.doc.chars[p];
            if (seen[index]) continue;
            seen[index] = true;
            visit([&](int i) { return font_value(text.doc.char_table[index], i); });
        }
    });
}

} // namespace

Word Services::Impl::font(Call& c, const Ref& node, unsigned slot) {
    auto& m = c.memory;
    auto& state = node->format;
    auto& text = *node->text;
    const bool lost = !state.duplicate && text.detached;
    auto current = [&] {
        return state.duplicate || state.cached ? state.values : font_values(text, *node->source, bounds(*node->source));
    };
    // Applies the defined ones of `values` to the range.
    auto apply = [&](const std::vector<std::pair<int, Value>>& values) -> Word {
        return visit(c, text, [&](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            const auto [from, to] = bounds(*node->source);
            auto change = [&](CharFormat& f) { for (const auto& [property, value] : values) apply_font(f, property, value); };
            if (from == to || from >= text.doc.size()) {
                if (node->source->kind == Node::Kind::selection) {
                    auto f = text.insertion_format();
                    change(f);
                    text.insertion = f;
                }
                if (text.doc.text.empty()) change(text.default_format);
                return hr::ok;
            }
            text.format_range(from, to, change);
            text.after_change(host, false);
            return hr::ok;
        });
    };
    auto set = [&](const std::vector<std::pair<int, Value>>& values) -> Word {
        if (state.duplicate || state.cached)
            for (const auto& [property, value] : values) {
                Value v = value;
                if (v.number == tom::toggle && !in_points(property))
                    v.number = state.values[std::size_t(property)].number == 0 ? tom::yes : tom::no;
                state.values[std::size_t(property)] = v;
            }
        return state.duplicate || state.deferred || values.empty() ? Word(hr::ok) : apply(values);
    };
    if (slot == 7) { // GetDuplicate
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        if (lost) return hr::released;
        const auto copy = create(c, Node::Kind::font, {Table::font}, node->text);
        copy->format.duplicate = true;
        copy->format.values = current();
        m.write(c.arg(1), copy->base);
        return hr::ok;
    }
    if (slot == 8 || slot == 10) { // SetDuplicate, IsEqual
        const auto other = find(c.arg(1));
        if (slot == 10 && c.arg(2)) m.write<Word>(c.arg(2), 0);
        if (!other || other->kind != Node::Kind::font) return slot == 10 ? hr::no : hr::invalid;
        if (lost || (!other->format.duplicate && other->text->detached)) return hr::released;
        const auto values = other->format.duplicate || other->format.cached
            ? other->format.values : font_values(*other->text, *other->source, bounds(*other->source));
        if (slot == 10) {
            const auto mine = current();
            const bool equal = std::equal(mine.begin(), mine.end(), values.begin(), values.end(), same);
            if (c.arg(2)) m.write<std::int32_t>(c.arg(2), equal ? tom::yes : tom::no);
            return equal ? hr::ok : hr::no;
        }
        std::vector<std::pair<int, Value>> defined;
        for (int i = 0; i < font_properties; ++i)
            if (!undefined(i, values[std::size_t(i)], in_points(i))) defined.push_back({i, values[std::size_t(i)]});
        return set(defined);
    }
    if (slot == 9) { // CanChange
        if (lost) return hr::released;
        const bool can = state.duplicate || !text.read_only();
        if (c.arg(1)) m.write<std::int32_t>(c.arg(1), can ? tom::yes : tom::no);
        return can ? hr::ok : hr::no;
    }
    if (slot == 11) { // Reset
        const auto value = std::int32_t(c.arg(1));
        if (lost) return hr::released;
        auto defaults = [&] {
            CharFormat f;                     // the TOM defaults, not the control's
            std::vector<Value> values;
            for (int i = 0; i < font_properties; ++i) values.push_back(font_value(f, i));
            return values;
        };
        if (value == tom::by_default) {
            if (state.duplicate) { state.values = defaults(); return hr::ok; }
            std::vector<std::pair<int, Value>> values;
            for (int i = 0; i < font_properties; ++i) values.push_back({i, font_value(text.default_format, i)});
            return set(values);
        }
        if (value == tom::undefined) {
            if (!state.duplicate) return hr::invalid;
            state.values.assign(font_properties, {});
            return hr::ok;
        }
        switch (value) {
        case tom::apply_now:
            if (state.duplicate) return hr::ok;
            if (std::exchange(state.deferred, false)) {
                std::vector<std::pair<int, Value>> values;
                for (int i = 0; i < font_properties; ++i)
                    if (!undefined(i, state.values[std::size_t(i)], in_points(i))) values.push_back({i, state.values[std::size_t(i)]});
                return apply(values);
            }
            return hr::ok;
        case tom::apply_later:
            if (!state.duplicate) { state.values = current(); state.cached = state.deferred = true; }
            return hr::ok;
        case tom::track:
            if (!state.duplicate) state.cached = state.deferred = false;
            return hr::ok;
        case tom::cache:
            if (!state.duplicate) { state.values = current(); state.cached = true; }
            return hr::ok;
        case tom::apply_tmp: return hr::ok;
        default: return hr::invalid;
        }
    }
    const int property = int(slot - 12) / 2;
    if (property >= font_properties) return hr::not_implemented;
    if (!(slot & 1)) { // getters
        if (!c.arg(1)) return hr::invalid;
        if (property == name) m.write<Va>(c.arg(1), 0);
        if (lost) return hr::released;
        const auto value = current()[std::size_t(property)];
        if (property == name) m.write(c.arg(1), bstr(c, value.name));
        else if (in_points(property)) m.write<float>(c.arg(1), value.points);
        else m.write<std::int32_t>(c.arg(1), value.number);
        return hr::ok;
    }
    Value value;
    if (property == name) { value.name = string(c, c.arg(1)); value.number = 0; }
    else if (in_points(property)) value.points = c.fp<float>(1);
    else value.number = std::int32_t(c.arg(1));
    if (lost) return hr::released;
    if (property != name && undefined(property, value, in_points(property))) return hr::ok;
    if (!valid_font(property, value)) return hr::invalid;
    return set({{property, value}});
}

// -------------------------------------------------------------- ITextPara

Word Services::Impl::para(Call& c, const Ref& node, unsigned slot) {
    auto& m = c.memory;
    auto& state = node->format;
    auto& text = *node->text;
    if (!state.duplicate && text.detached) {
        if ((slot == 7) && c.arg(1)) m.write<Va>(c.arg(1), 0);
        return hr::released;
    }
    auto collect = [&](Text& from_text, const Node& range) {
        const auto [from, to] = bounds(range);
        const auto list = from_text.paragraphs(std::min(from, from_text.doc.size()), std::min(to, from_text.doc.size()));
        return merged(para_properties, para_points, -1, [&](const auto& visit) {
            for (auto p : list) {
                const auto& f = from_text.doc.para_table[from_text.doc.para_at(p)];
                visit([&](int i) { return para_value(f, i); });
            }
        });
    };
    auto tabs_of = [&](Text& from_text, const Node& range) {
        std::vector<float> tabs;
        const auto at = std::min(bounds(range).first, from_text.doc.size());
        for (auto t : from_text.doc.para_table[from_text.doc.para_at(at)].tabs) tabs.push_back(t / 20.0f);
        return tabs;
    };
    auto current = [&] { return state.duplicate || state.cached ? state.values : collect(text, *node->source); };
    auto tabs = [&] { return state.duplicate ? state.tabs : tabs_of(text, *node->source); };
    auto modify = [&](const std::function<void(ParaFormat&)>& change) -> Word {
        return visit(c, text, [&](Host& host) -> Word {
            if (text.read_only()) return hr::denied;
            const auto [from, to] = bounds(*node->source);
            text.format_paragraphs(from, to, change);
            text.after_change(host, false);
            return hr::ok;
        });
    };
    auto set = [&](const std::vector<std::pair<int, Value>>& values) -> Word {
        if (state.duplicate || state.cached)
            for (const auto& [property, value] : values) state.values[std::size_t(property)] = value;
        if (state.duplicate || state.deferred || values.empty()) return hr::ok;
        return modify([&](ParaFormat& p) { for (const auto& [property, value] : values) apply_para(p, property, value); });
    };
    // {property, setter} of each accessor slot from 12 to 49.
    struct Accessor { int property; bool setter; };
    static constexpr Accessor accessors[]{
        {para_style, false}, {para_style, true}, {alignment, false}, {alignment, true}, {hyphenation, false},
        {hyphenation, true}, {first_indent, false}, {keep_together, false}, {keep_together, true}, {keep_with_next, false},
        {keep_with_next, true}, {left_indent, false}, {line_spacing, false}, {line_rule, false}, {list_alignment, false},
        {list_alignment, true}, {list_level, false}, {list_level, true}, {list_start, false}, {list_start, true},
        {list_tab, false}, {list_tab, true}, {list_type, false}, {list_type, true}, {no_line_number, false},
        {no_line_number, true}, {page_break, false}, {page_break, true}, {right_indent, false}, {right_indent, true},
        {-1, true}, {-2, true}, {space_after, false}, {space_after, true}, {space_before, false}, {space_before, true},
        {widow_control, false}, {widow_control, true}};
    auto twips = [](float points) { return std::int32_t(std::lround(points * 20)); };
    switch (slot) {
    case 7: { // GetDuplicate
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        const auto copy = create(c, Node::Kind::para, {Table::para}, node->text);
        copy->format.duplicate = true;
        copy->format.values = current();
        copy->format.tabs = tabs();
        m.write(c.arg(1), copy->base);
        return hr::ok;
    }
    case 8: case 10: { // SetDuplicate, IsEqual
        const auto other = find(c.arg(1));
        if (slot == 10 && c.arg(2)) m.write<Word>(c.arg(2), 0);
        if (!other || other->kind != Node::Kind::para) return slot == 10 ? hr::no : hr::invalid;
        if (!other->format.duplicate && other->text->detached) return hr::released;
        const auto values = other->format.duplicate || other->format.cached ? other->format.values
                                                                            : collect(*other->text, *other->source);
        const auto other_tabs = other->format.duplicate ? other->format.tabs : tabs_of(*other->text, *other->source);
        if (slot == 10) {
            const auto mine = current();
            const bool equal = std::equal(mine.begin(), mine.end(), values.begin(), values.end(), same) && tabs() == other_tabs;
            if (c.arg(2)) m.write<std::int32_t>(c.arg(2), equal ? tom::yes : tom::no);
            return equal ? hr::ok : hr::no;
        }
        if (state.duplicate) { state.values = values; state.tabs = other_tabs; return hr::ok; }
        return modify([&](ParaFormat& p) {
            for (int i = 0; i < para_properties; ++i)
                if (!undefined(i, values[std::size_t(i)], para_points(i))) apply_para(p, i, values[std::size_t(i)]);
            const auto& left = values[left_indent], & first = values[first_indent];
            if (!undefined(0, left, true) && !undefined(0, first, true)) {
                p.start = twips(left.points + first.points);
                p.offset = -twips(first.points);
            }
            if (!undefined(0, values[line_rule], false) && !undefined(0, values[line_spacing], true)) {
                p.rule = std::uint8_t(values[line_rule].number);
                p.line = twips(values[line_spacing].points);
            }
            p.tabs.clear();
            for (auto t : other_tabs) p.tabs.push_back(twips(t));
        });
    }
    case 9: { // CanChange
        const bool can = state.duplicate || !text.read_only();
        if (c.arg(1)) m.write<std::int32_t>(c.arg(1), can ? tom::yes : tom::no);
        return can ? hr::ok : hr::no;
    }
    case 11: { // Reset
        const auto value = std::int32_t(c.arg(1));
        if (value == tom::by_default) {
            if (state.duplicate) {
                state.values.clear();
                for (int i = 0; i < para_properties; ++i) state.values.push_back(para_value(ParaFormat{}, i));
                state.tabs.clear();
                return hr::ok;
            }
            return modify([](ParaFormat& p) { p = ParaFormat{}; });
        }
        if (value == tom::undefined) {
            if (!state.duplicate) return hr::invalid;
            state.values.assign(para_properties, {});
            return hr::ok;
        }
        if (state.duplicate) return value >= tom::apply_now && value <= tom::apply_tmp ? hr::ok : hr::invalid;
        if (value == tom::cache || value == tom::apply_later) {
            state.values = current();
            state.cached = true;
            state.deferred = value == tom::apply_later;
            return hr::ok;
        }
        if (value == tom::track) { state.cached = state.deferred = false; return hr::ok; }
        if (value == tom::apply_now) {
            if (!std::exchange(state.deferred, false)) return hr::ok;
            std::vector<std::pair<int, Value>> values;
            for (int i = 0; i < para_properties; ++i)
                if (!undefined(i, state.values[std::size_t(i)], para_points(i))) values.push_back({i, state.values[std::size_t(i)]});
            return set(values);
        }
        return hr::invalid;
    }
    case 42: { // SetIndents(first, left, right)
        const float first = c.fp<float>(1), left = c.fp<float>(2), right = c.fp<float>(3);
        if (state.duplicate) {
            state.values[first_indent].points = first;
            state.values[left_indent].points = left;
            state.values[right_indent].points = right;
            return hr::ok;
        }
        return modify([&](ParaFormat& p) {
            const float undefined_points = float(tom::undefined);
            const float old_first = -p.offset / 20.0f, old_left = (p.start + p.offset) / 20.0f;
            const float f = first == undefined_points ? old_first : first, l = left == undefined_points ? old_left : left;
            p.start = twips(l + f);
            p.offset = -twips(f);
            if (right != undefined_points) p.right = twips(right);
        });
    }
    case 43: { // SetLineSpacing(rule, spacing)
        const auto rule = std::int32_t(c.arg(1));
        const float value = c.fp<float>(2);
        if (rule < 0 || rule > 5) return hr::invalid;
        if (state.duplicate) {
            state.values[line_rule].number = rule;
            state.values[line_spacing].points = value;
            return hr::ok;
        }
        return modify([&](ParaFormat& p) { p.rule = std::uint8_t(rule); p.line = twips(value); });
    }
    case 50: // GetTabCount
        if (!c.arg(1)) return hr::invalid;
        m.write<Word>(c.arg(1), Word(tabs().size()));
        return hr::ok;
    case 51: case 53: { // AddTab(position, align, leader), DeleteTab(position)
        const float at = c.fp<float>(1);
        if (at <= 0) return hr::invalid;
        auto edit = [&](auto& list, auto value) {
            const auto it = std::lower_bound(list.begin(), list.end(), value);
            const bool present = it != list.end() && *it == value;
            if (slot == 51) { if (!present && list.size() < 32) list.insert(it, value); return true; }
            if (present) list.erase(it);
            return present;
        };
        if (state.duplicate) return edit(state.tabs, at) ? hr::ok : hr::no;
        bool done = false;
        const auto result = modify([&](ParaFormat& p) { done |= edit(p.tabs, twips(at)); });
        return result ? result : done ? Word(hr::ok) : Word(hr::no);
    }
    case 52: // ClearAllTabs
        if (state.duplicate) { state.tabs.clear(); return hr::ok; }
        return modify([](ParaFormat& p) { p.tabs.clear(); });
    case 54: { // GetTab(index, position, align, leader)
        const auto list = tabs();
        const auto index = std::int32_t(c.arg(1));
        if (!c.arg(2) || !c.arg(3) || !c.arg(4)) return hr::invalid;
        if (index < 0 || std::size_t(index) >= list.size()) return hr::no;
        m.write<float>(c.arg(2), list[std::size_t(index)]);
        m.write<Word>(c.arg(3), 0);
        m.write<Word>(c.arg(4), 0);
        return hr::ok;
    }
    default: break;
    }
    if (slot < 12 || slot - 12 >= std::size(accessors)) return hr::not_implemented;
    const auto [property, setter] = accessors[slot - 12];
    if (!setter) {
        if (!c.arg(1)) return hr::invalid;
        const auto value = current()[std::size_t(property)];
        if (para_points(property)) m.write<float>(c.arg(1), value.points);
        else m.write<std::int32_t>(c.arg(1), value.number);
        return hr::ok;
    }
    Value value;
    if (para_points(property)) value.points = c.fp<float>(1);
    else value.number = std::int32_t(c.arg(1));
    if (undefined(property, value, para_points(property))) return hr::ok;
    if (property == alignment && (value.number < 0 || value.number > 3)) return hr::invalid;
    if (para_effect(property) && value.number != tom::yes && value.number != tom::no && value.number != tom::toggle)
        return hr::invalid;
    return set({{property, value}});
}

// ----------------------------------------------------------- ITextDocument

Word Services::Impl::open(Call& c, Text& text, Host& host) {
    auto& m = c.memory;
    const Va variant = c.arg(1);
    const Word flags = Word(c.arg(2)), code_page = Word(c.arg(3));
    if (!variant || m.read<std::uint16_t>(variant) != 8) return hr::invalid; // an IStream is not supported
    const auto name = string(c, m.read<Va>(variant + 8));
    if (name.empty()) return hr::invalid;
    static constexpr Word dispositions[]{4, 1, 2, 3, 4, 5}; // default OPEN_ALWAYS, then the CreateFile values
    const Word create = (flags >> 4) & 0xf;
    if (create > 5) return hr::invalid;
    const bool read_only = flags & 0x100;
    const Word access = 0x80000000u | (read_only ? 0 : 0x40000000u);
    const Word share = (flags & 0x200 ? 0 : 1) | (flags & 0x400 ? 0 : 2);
    Block path(*this, c, (name.size() + 1) * 2);
    m.write(path.address, name.c_str(), (name.size() + 1) * 2);
    c.error(0);
    // Truncation needs write access whatever the caller asked for.
    const Va file = self.system(c, "CreateFileW", {path.address, create == 5 ? access | 0x40000000u : access, share, 0,
                                                   dispositions[create], 0x80, 0});
    if (!file || file == ~Va{0}) return hr::win32(c.error());
    std::string bytes;
    {
        constexpr Va chunk = 16384;
        Block buffer(*this, c, chunk + 8);
        for (;;) {
            m.write<Word>(buffer.address + chunk, 0);
            if (!Word(self.system(c, "ReadFile", {file, buffer.address, chunk, buffer.address + chunk, 0}))) break;
            const auto count = m.read<Word>(buffer.address + chunk);
            if (!count) break;
            const auto at = bytes.size();
            bytes.resize(at + count);
            m.read(buffer.address, bytes.data() + at, count);
        }
    }
    if (text.detached) { self.system(c, "CloseHandle", {file}); return hr::released; }
    const Word type = flags & 0xf;
    const bool rich = type != 2 && rtf::detect(bytes);
    if (type == 1 && !rich && !bytes.empty()) { self.system(c, "CloseHandle", {file}); return hr::fail; }
    const bool insert = flags & 0x1000;       // tomPasteFile replaces the selection only
    if (rich) {
        if (!insert) { text.doc.clear(); text.anchor = text.caret = 0; }
        text.insert_rtf(rtf::read(bytes, text.default_format, ParaFormat{}), !insert);
    } else {
        std::string_view body = bytes;
        Word encoding = code_page ? code_page : 65001;
        if (body.starts_with("\xef\xbb\xbf")) { body.remove_prefix(3); encoding = 65001; }
        else if (body.starts_with("\xff\xfe")) { body.remove_prefix(2); encoding = 1200; }
        const auto content = text.decode(body, encoding);
        if (insert) text.replace_selection(content, true, 0, false, &host);
        else text.set_text(content, false);
    }
    if (!insert) {
        text.anchor = text.caret = 0;
        text.modified = false;
        text.file_name = name;
        if (const Va previous = std::exchange(text.file, 0)) self.system(c, "CloseHandle", {previous});
    }
    // A denied share mode lasts as long as the document has the file.
    if (!insert && (flags & 0x600)) text.file = file;
    else self.system(c, "CloseHandle", {file});
    text.after_change(host, true);
    return hr::ok;
}

Word Services::Impl::save(Call& c, Text& text) {
    auto& m = c.memory;
    const Va variant = c.arg(1);
    const Word flags = Word(c.arg(2)), code_page = Word(c.arg(3));
    auto name = text.file_name;
    if (variant && m.read<std::uint16_t>(variant) == 8) name = string(c, m.read<Va>(variant + 8));
    else if (variant && m.read<std::uint16_t>(variant) > 1 && m.read<std::uint16_t>(variant) != 10) return hr::invalid;
    if (name.empty()) return hr::invalid;
    const Word create = (flags >> 4) & 0xf;
    if (create > 5) return hr::invalid;
    static constexpr Word dispositions[]{2, 1, 2, 3, 4, 5}; // saving replaces the file by default
    const Word type = flags & 0xf;
    const auto extension = name.size() > 4 ? name.substr(name.size() - 4) : std::u16string{};
    const bool rich = type == 1 || (type != 2 && (extension == u".rtf" || extension == u".RTF"));
    const auto bytes = rich ? rtf::write(text.doc, 0, text.doc.size(), text.default_format, true)
                            : text.encode(text.plain(0, text.doc.size(), true), code_page ? code_page : 65001);
    if (const Va previous = std::exchange(text.file, 0)) self.system(c, "CloseHandle", {previous});
    Block path(*this, c, (name.size() + 1) * 2);
    m.write(path.address, name.c_str(), (name.size() + 1) * 2);
    c.error(0);
    const Va file = self.system(c, "CreateFileW", {path.address, 0x40000000u, 1, 0, dispositions[create], 0x80, 0});
    if (!file || file == ~Va{0}) return hr::win32(c.error());
    Word result = hr::ok;
    if (!bytes.empty()) {
        Block buffer(*this, c, bytes.size() + 8);
        const Va count = buffer.address + ((bytes.size() + 3) & ~std::size_t{3});
        m.write(buffer.address, bytes.data(), bytes.size());
        if (!Word(self.system(c, "WriteFile", {file, buffer.address, Va(bytes.size()), count, 0}))) result = hr::win32(c.error());
    }
    self.system(c, "CloseHandle", {file});
    if (!result) { text.file_name = name; text.modified = false; }
    return result;
}

Word Services::Impl::document(Call& c, const Ref& node, unsigned slot) {
    auto& m = c.memory;
    auto& text = *node->text;
    auto number = [&](Va out, std::int32_t value) -> Word {
        if (!out) return hr::invalid;
        m.write(out, value);
        return hr::ok;
    };
    if (text.detached) return hr::released;
    switch (slot) {
    case 7: // GetName
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        if (text.file_name.empty()) return hr::no;
        m.write(c.arg(1), bstr(c, text.file_name));
        return hr::ok;
    case 8: case 37: // GetSelection
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        m.write(c.arg(1), selection_object(c, node->text));
        return hr::ok;
    case 9: return number(c.arg(1), 1);
    case 11: return number(c.arg(1), text.modified ? tom::no : tom::yes);
    case 12: text.modified = Word(c.arg(1)) == 0; return hr::ok;
    case 13:
        if (!c.arg(1)) return hr::invalid;
        m.write<float>(c.arg(1), text.default_tab);
        return hr::ok;
    case 14: {
        const float value = c.fp<float>(1);
        if (!(value > 0) || value > 1638) return hr::invalid;
        text.default_tab = value;
        text.layout_valid = false;
        text.needs_paint = true;
        return hr::ok;
    }
    case 15: // New
        return visit(c, text, [&](Host& host) -> Word {
            if (const Va file = std::exchange(text.file, 0)) self.system(c, "CloseHandle", {file});
            text.file_name.clear();
            text.set_text(u"", false);
            text.after_change(host, true);
            return hr::ok;
        });
    case 16: return visit(c, text, [&](Host& host) { return open(c, text, host); });
    case 17: return save(c, text);
    case 18: ++text.frozen; return c.arg(1) ? number(c.arg(1), text.frozen) : Word(hr::ok);
    case 19: {
        if (text.frozen) --text.frozen;
        if (c.arg(1)) number(c.arg(1), text.frozen);
        if (text.frozen) return hr::no;
        visit(c, text, [&](Host&) -> Word { return hr::ok; });   // repaints what changed meanwhile
        return hr::ok;
    }
    case 20: if (!text.edit_depth++) text.edit_group = ++text.next_group; return hr::ok;
    case 21:
        if (!text.edit_depth) return hr::no;
        if (!--text.edit_depth) text.edit_group = 0;
        return hr::ok;
    case 22: case 23: { // Undo, Redo(count, done)
        const auto count = std::int32_t(c.arg(1));
        const Va out = c.arg(2);
        if (out) m.write<Word>(out, 0);
        using Undo = Text::Undo;
        if (slot == 22) {
            if (count == tom::no) {
                text.undo_mode = Undo::off;
                text.undo.clear();
                text.redo.clear();
                text.objects_changed = true;
                return hr::ok;
            }
            if (count == tom::yes || count == tom::resume) {
                // tomTrue does not end a suspension.
                if (count == tom::resume || text.undo_mode == Undo::off) text.undo_mode = Undo::on;
                return hr::no;
            }
            if (count == tom::suspend) {
                if (text.undo_mode == Undo::on) text.undo_mode = Undo::suspended;
                return hr::no;
            }
        } else if (!count) return hr::ok;
        if (count < 0) return hr::no;
        return visit(c, text, [&](Host& host) -> Word {
            std::int32_t done = 0;
            while (done < count && (slot == 22 ? text.undo_step(host) : text.redo_step(host))) ++done;
            if (out) m.write(out, done);
            return done ? hr::ok : hr::no;
        });
    }
    case 24: // Range
        if (!c.arg(3)) return hr::invalid;
        m.write<Va>(c.arg(3), 0);
        {
            const auto object = range_object(c, node->text, 0, 0);
            set_bounds(*object, std::int32_t(c.arg(1)), std::int32_t(c.arg(2)));
            m.write(c.arg(3), object->base);
        }
        return hr::ok;
    case 25: { // RangeFromPoint(x, y, range)
        const std::array<std::int32_t, 2> screen{std::int32_t(c.arg(1)), std::int32_t(c.arg(2))};
        const Va out = c.arg(3);
        if (!out) return hr::invalid;
        m.write<Va>(out, 0);
        return visit(c, text, [&](Host& host) -> Word {
            const Va page = host.scratch(8);
            m.write(page, screen);
            if (host.hwnd) self.system(c, "ScreenToClient", {host.hwnd, page});
            const auto point = m.read<std::array<std::int32_t, 2>>(page);
            const auto at = text.position_at(host, point[0], point[1]);
            m.write(out, range_object(c, node->text, at, at)->base);
            return hr::ok;
        });
    }
    // ITextDocument2 as riched20 has it.
    case 34: return number(c.arg(1), text.event_mask ? tom::yes : tom::no);
    case 36: { // GetClientRect(type, left, top, right, bottom)
        const std::array<Va, 4> out{c.arg(2), c.arg(3), c.arg(4), c.arg(5)};
        for (const Va address : out) if (!address) return hr::invalid;
        return visit(c, text, [&](Host& host) -> Word {
            const Va page = host.scratch(16);
            m.write(page, std::array<std::int32_t, 4>{host.area.left, host.area.top, host.area.right, host.area.bottom});
            if (host.hwnd) {
                self.system(c, "ClientToScreen", {host.hwnd, page});
                self.system(c, "ClientToScreen", {host.hwnd, page + 8});
            }
            const auto rect = m.read<std::array<std::int32_t, 4>>(page);
            for (int i = 0; i < 4; ++i) m.write(out[std::size_t(i)], rect[std::size_t(i)]);
            return hr::ok;
        });
    }
    case 38: { // GetWindow
        const Va out = c.arg(1);
        if (!out) return hr::invalid;
        return visit(c, text, [&](Host& host) -> Word { m.write<Word>(out, Word(host.hwnd)); return hr::ok; });
    }
    case 40: case 44: // UpdateWindow, Update
        return visit(c, text, [&](Host& host) -> Word {
            text.needs_paint = true;
            if (host.hwnd) self.system(c, "UpdateWindow", {host.hwnd});
            return hr::ok;
        });
    case 41: { // CheckTextLimit(count, excess)
        const auto count = std::int64_t(std::int32_t(c.arg(1)));
        const auto excess = std::int64_t(text.doc.size()) + count - std::int64_t(text.limit);
        return number(c.arg(2), std::int32_t(std::clamp<std::int64_t>(excess, 0, 0x7fffffff)));
    }
    case 42: return hr::no;                   // IMEInProgress
    default: return hr::not_implemented;
    }
}

} // namespace transmute::win64::richedit
