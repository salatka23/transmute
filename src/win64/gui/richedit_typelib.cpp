// The Text Object Model type library (tom.h) as a typelib::Library, so the
// Automation runtime can answer ITypeInfo for the RichEdit objects and run
// IDispatch::Invoke through their vtables. Member names, dispatch
// identifiers and signatures are those Microsoft documents for
// ITextDocument, ITextRange, ITextSelection, ITextFont, ITextPara and
// ITextStoryRanges:
// https://learn.microsoft.com/windows/win32/api/tom/

#include "win64/gui/richedit_com.hpp"

#include <span>
#include <stdexcept>

namespace transmute::win64::richedit {
namespace {

using namespace typelib;

// Signature letters: l long, f float, b BSTR, v VARIANT*, r ITextRange*,
// n ITextFont*, p ITextPara*. Upper case is an [out] pointer to the same;
// D ITextDocument... S ITextSelection**, T ITextStoryRanges**, U IUnknown**.
// The last upper-case parameter of a getter or a method is its [retval],
// except after '-', where every pointer is a plain [out].
struct Member { char kind; const char* name; std::int32_t id; const char* signature; };

constexpr Member document[]{
    {'g', "Name", 0, "B"}, {'g', "Selection", 1, "S"}, {'g', "StoryCount", 2, "L"}, {'g', "StoryRanges", 3, "T"},
    {'g', "Saved", 4, "L"}, {'p', "Saved", 4, "l"}, {'g', "DefaultTabStop", 5, "F"}, {'p', "DefaultTabStop", 5, "f"},
    {'m', "New", 6, ""}, {'m', "Open", 7, "vll"}, {'m', "Save", 8, "vll"}, {'m', "Freeze", 9, "L"},
    {'m', "Unfreeze", 10, "L"}, {'m', "BeginEditCollection", 11, ""}, {'m', "EndEditCollection", 12, ""},
    {'m', "Undo", 13, "lL"}, {'m', "Redo", 14, "lL"}, {'m', "Range", 15, "llR"}, {'m', "RangeFromPoint", 16, "llR"}};

constexpr Member range[]{
    {'g', "Text", 0, "B"}, {'p', "Text", 0, "b"}, {'g', "Char", 0x201, "L"}, {'p', "Char", 0x201, "l"},
    {'g', "Duplicate", 0x202, "R"}, {'g', "FormattedText", 0x203, "R"}, {'p', "FormattedText", 0x203, "r"},
    {'g', "Start", 0x204, "L"}, {'p', "Start", 0x204, "l"}, {'g', "End", 0x205, "L"}, {'p', "End", 0x205, "l"},
    {'g', "Font", 0x206, "N"}, {'p', "Font", 0x206, "n"}, {'g', "Para", 0x207, "P"}, {'p', "Para", 0x207, "p"},
    {'g', "StoryLength", 0x208, "L"}, {'g', "StoryType", 0x209, "L"}, {'m', "Collapse", 0x210, "l"},
    {'m', "Expand", 0x211, "lL"}, {'m', "GetIndex", 0x212, "lL"}, {'m', "SetIndex", 0x213, "lll"},
    {'m', "SetRange", 0x214, "ll"}, {'m', "InRange", 0x215, "rL"}, {'m', "InStory", 0x216, "rL"},
    {'m', "IsEqual", 0x217, "rL"}, {'m', "Select", 0x218, ""}, {'m', "StartOf", 0x219, "llL"},
    {'m', "EndOf", 0x220, "llL"}, {'m', "Move", 0x221, "llL"}, {'m', "MoveStart", 0x222, "llL"},
    {'m', "MoveEnd", 0x223, "llL"}, {'m', "MoveWhile", 0x224, "vlL"}, {'m', "MoveStartWhile", 0x225, "vlL"},
    {'m', "MoveEndWhile", 0x226, "vlL"}, {'m', "MoveUntil", 0x227, "vlL"}, {'m', "MoveStartUntil", 0x228, "vlL"},
    {'m', "MoveEndUntil", 0x229, "vlL"}, {'m', "FindText", 0x230, "bllL"}, {'m', "FindTextStart", 0x231, "bllL"},
    {'m', "FindTextEnd", 0x232, "bllL"}, {'m', "Delete", 0x233, "llL"}, {'m', "Cut", 0x234, "V"},
    {'m', "Copy", 0x235, "V"}, {'m', "Paste", 0x236, "vl"}, {'m', "CanPaste", 0x237, "vlL"},
    {'m', "CanEdit", 0x238, "L"}, {'m', "ChangeCase", 0x239, "l"}, {'m', "GetPoint", 0x240, "l-LL"},
    {'m', "SetPoint", 0x241, "llll"}, {'m', "ScrollIntoView", 0x242, "l"}, {'m', "GetEmbeddedObject", 0x243, "U"}};

constexpr Member selection[]{
    {'g', "Flags", 0x101, "L"}, {'p', "Flags", 0x101, "l"}, {'g', "Type", 0x102, "L"},
    {'m', "MoveLeft", 0x103, "lllL"}, {'m', "MoveRight", 0x104, "lllL"}, {'m', "MoveUp", 0x105, "lllL"},
    {'m', "MoveDown", 0x106, "lllL"}, {'m', "HomeKey", 0x107, "llL"}, {'m', "EndKey", 0x108, "llL"},
    {'m', "TypeText", 0x109, "b"}};

constexpr Member font[]{
    {'g', "Duplicate", 0, "N"}, {'p', "Duplicate", 0, "n"}, {'m', "CanChange", 0x301, "L"},
    {'m', "IsEqual", 0x302, "nL"}, {'m', "Reset", 0x303, "l"}, {'g', "Style", 0x304, "L"}, {'p', "Style", 0x304, "l"},
    {'g', "AllCaps", 0x305, "L"}, {'p', "AllCaps", 0x305, "l"}, {'g', "Animation", 0x306, "L"},
    {'p', "Animation", 0x306, "l"}, {'g', "BackColor", 0x307, "L"}, {'p', "BackColor", 0x307, "l"},
    {'g', "Bold", 0x308, "L"}, {'p', "Bold", 0x308, "l"}, {'g', "Emboss", 0x309, "L"}, {'p', "Emboss", 0x309, "l"},
    {'g', "ForeColor", 0x310, "L"}, {'p', "ForeColor", 0x310, "l"}, {'g', "Hidden", 0x311, "L"},
    {'p', "Hidden", 0x311, "l"}, {'g', "Engrave", 0x312, "L"}, {'p', "Engrave", 0x312, "l"},
    {'g', "Italic", 0x313, "L"}, {'p', "Italic", 0x313, "l"}, {'g', "Kerning", 0x314, "F"},
    {'p', "Kerning", 0x314, "f"}, {'g', "LanguageID", 0x315, "L"}, {'p', "LanguageID", 0x315, "l"},
    {'g', "Name", 0x316, "B"}, {'p', "Name", 0x316, "b"}, {'g', "Outline", 0x317, "L"}, {'p', "Outline", 0x317, "l"},
    {'g', "Position", 0x318, "F"}, {'p', "Position", 0x318, "f"}, {'g', "Protected", 0x319, "L"},
    {'p', "Protected", 0x319, "l"}, {'g', "Shadow", 0x320, "L"}, {'p', "Shadow", 0x320, "l"},
    {'g', "Size", 0x321, "F"}, {'p', "Size", 0x321, "f"}, {'g', "SmallCaps", 0x322, "L"},
    {'p', "SmallCaps", 0x322, "l"}, {'g', "Spacing", 0x323, "F"}, {'p', "Spacing", 0x323, "f"},
    {'g', "StrikeThrough", 0x324, "L"}, {'p', "StrikeThrough", 0x324, "l"}, {'g', "Subscript", 0x325, "L"},
    {'p', "Subscript", 0x325, "l"}, {'g', "Superscript", 0x326, "L"}, {'p', "Superscript", 0x326, "l"},
    {'g', "Underline", 0x327, "L"}, {'p', "Underline", 0x327, "l"}, {'g', "Weight", 0x328, "L"},
    {'p', "Weight", 0x328, "l"}};

constexpr Member para[]{
    {'g', "Duplicate", 0, "P"}, {'p', "Duplicate", 0, "p"}, {'m', "CanChange", 0x401, "L"},
    {'m', "IsEqual", 0x402, "pL"}, {'m', "Reset", 0x403, "l"}, {'g', "Style", 0x404, "L"}, {'p', "Style", 0x404, "l"},
    {'g', "Alignment", 0x405, "L"}, {'p', "Alignment", 0x405, "l"}, {'g', "Hyphenation", 0x406, "L"},
    {'p', "Hyphenation", 0x406, "l"}, {'g', "FirstLineIndent", 0x407, "F"}, {'g', "KeepTogether", 0x408, "L"},
    {'p', "KeepTogether", 0x408, "l"}, {'g', "KeepWithNext", 0x409, "L"}, {'p', "KeepWithNext", 0x409, "l"},
    {'g', "LeftIndent", 0x410, "F"}, {'g', "LineSpacing", 0x411, "F"}, {'g', "LineSpacingRule", 0x412, "L"},
    {'g', "ListAlignment", 0x413, "L"}, {'p', "ListAlignment", 0x413, "l"}, {'g', "ListLevelIndex", 0x414, "L"},
    {'p', "ListLevelIndex", 0x414, "l"}, {'g', "ListStart", 0x415, "L"}, {'p', "ListStart", 0x415, "l"},
    {'g', "ListTab", 0x416, "F"}, {'p', "ListTab", 0x416, "f"}, {'g', "ListType", 0x417, "L"},
    {'p', "ListType", 0x417, "l"}, {'g', "NoLineNumber", 0x418, "L"}, {'p', "NoLineNumber", 0x418, "l"},
    {'g', "PageBreakBefore", 0x419, "L"}, {'p', "PageBreakBefore", 0x419, "l"}, {'g', "RightIndent", 0x420, "F"},
    {'p', "RightIndent", 0x420, "f"}, {'m', "SetIndents", 0x421, "fff"}, {'m', "SetLineSpacing", 0x422, "lf"},
    {'g', "SpaceAfter", 0x423, "F"}, {'p', "SpaceAfter", 0x423, "f"}, {'g', "SpaceBefore", 0x424, "F"},
    {'p', "SpaceBefore", 0x424, "f"}, {'g', "WidowControl", 0x425, "L"}, {'p', "WidowControl", 0x425, "l"},
    {'g', "TabCount", 0x426, "L"}, {'m', "AddTab", 0x427, "fll"}, {'m', "ClearAllTabs", 0x428, ""},
    {'m', "DeleteTab", 0x429, "f"}, {'m', "GetTab", 0x430, "l-FLL"}};

constexpr Member stories[]{{'g', "_NewEnum", -4, "U"}, {'m', "Item", 0, "lR"}, {'g', "Count", 2, "L"}};

struct Interface {
    const char16_t* name;
    std::uint16_t data3;          // {8CC497xx-A1DF-11CE-8098-00AA0047BE5D}
    int base;                     // index of the base interface, -1 for IDispatch
    std::span<const Member> members;
};
constexpr Interface interfaces[]{
    {u"ITextDocument", 0xc0, -1, document}, {u"ITextRange", 0xc2, -1, range},
    {u"ITextSelection", 0xc1, 1, selection}, {u"ITextFont", 0xc3, -1, font}, {u"ITextPara", 0xc4, -1, para},
    {u"ITextStoryRanges", 0xc5, -1, stories}};

Type simple(std::uint16_t vt) { Type t; t.vt = vt; return t; }
Type pointer(Type inner) {
    Type t;
    t.vt = 26;                    // VT_PTR
    t.inner = std::make_shared<Type>(std::move(inner));
    return t;
}
Type reference(int index) { Type t; t.vt = 29; t.href = local_href(std::size_t(index)); return pointer(std::move(t)); }

Type letter(char c) {
    switch (c) {
    case 'l': return simple(3);
    case 'f': return simple(4);
    case 'b': return simple(8);
    case 'v': return pointer(simple(12));
    case 'r': return reference(tom_range);
    case 's': return reference(tom_selection);
    case 'n': return reference(tom_font);
    case 'p': return reference(tom_para);
    case 't': return reference(tom_stories);
    case 'u': return simple(13);
    default: throw std::logic_error("TOM signature");
    }
}

} // namespace

std::size_t tom_methods(TomType type) {
    const auto& entry = interfaces[type];
    return entry.members.size() + (entry.base >= 0 ? tom_methods(TomType(entry.base)) : 7);
}

Guid tom_iid(TomType type) {
    return {std::uint8_t(interfaces[type].data3), 0x97, 0xc4, 0x8c, 0xdf, 0xa1, 0xce, 0x11,
            0x80, 0x98, 0x00, 0xaa, 0x00, 0x47, 0xbe, 0x5d};
}

std::shared_ptr<Library> tom_library() {
    static const auto library = [] {
        auto lib = std::make_shared<Library>();
        lib->guid = {0xc9, 0x97, 0xc4, 0x8c, 0xdf, 0xa1, 0xce, 0x11, 0x80, 0x98, 0x00, 0xaa, 0x00, 0x47, 0xbe, 0x5d};
        lib->major = 1;
        lib->name = u"tom";
        lib->has_name = true;
        Import stdole;
        stdole.lib = {0x30, 0x04, 0x02, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
        stdole.major = 2;
        stdole.file = u"stdole2.tlb";
        stdole.type = {0x00, 0x04, 0x02, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
        lib->imports.push_back(stdole);
        lib->dispatch = import_href(0);
        for (std::size_t i = 0; i < std::size(interfaces); ++i) {
            const auto& entry = interfaces[i];
            auto info = std::make_shared<Info>();
            info->kind = 4;                                   // TKIND_DISPATCH
            info->flags = 0x40 | 0x80 | 0x100 | 0x1000;       // dual, nonextensible, oleautomation, dispatchable
            info->name = entry.name;
            info->has_guid = true;
            info->guid = tom_iid(TomType(i));
            info->align = info->size = 8;
            info->impls = {{entry.base < 0 ? lib->dispatch : local_href(std::size_t(entry.base)), 0, {}}};
            const auto first = entry.base < 0 ? 7 : tom_methods(TomType(entry.base));
            info->vft = std::uint16_t(8 * tom_methods(TomType(i)));
            for (std::size_t k = 0; k < entry.members.size(); ++k) {
                const auto& member = entry.members[k];
                Func f;
                f.memid = member.id;
                f.invkind = member.kind == 'g' ? 2 : member.kind == 'p' ? 4 : 1;
                f.vft = std::int16_t(8 * (first + k));
                f.result = simple(25);                        // HRESULT
                for (const char* n = member.name; *n; ++n) f.name.push_back(char16_t(*n));
                bool plain = false;
                for (const char* s = member.signature; *s; ++s) {
                    if (*s == '-') { plain = true; continue; }
                    const bool out = *s >= 'A' && *s <= 'Z';
                    Param p;
                    p.named = true;
                    p.name = out ? u"pValue" : u"Value";
                    p.type = letter(char(*s | 0x20));
                    // A VARIANT* [out] is already the pointer.
                    if (out && *s != 'V') p.type = pointer(std::move(p.type));
                    p.flags = out ? (!plain && !s[1] && *s != 'V' ? 2 | 8 : 2) : 1;
                    f.params.push_back(std::move(p));
                }
                info->funcs.push_back(std::move(f));
            }
            lib->infos.push_back(std::move(info));
        }
        return lib;
    }();
    return library;
}

} // namespace transmute::win64::richedit
