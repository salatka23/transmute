#pragma once

// Internal to richedit_com.cpp, richedit_tom.cpp and richedit_host.cpp:
// the guest COM objects behind a RichEdit control.

#include "win64/gui/richedit_com.hpp"
#include "win64/gui/richedit_control.hpp"

namespace transmute::win64::richedit {

using Text = Control::Impl;

namespace hr {
enum : Word {
    ok = 0, no = 1, not_implemented = 0x80004001u, no_interface = 0x80004002u, pointer = 0x80004003u,
    fail = 0x80004005u, unexpected = 0x8000ffffu, denied = 0x80070005u, no_memory = 0x8007000eu,
    invalid = 0x80070057u, released = 0x800401ffu, bad_format = 0x80040064u, no_aggregation = 0x80040110u,
};
inline Word win32(Word error) { return error ? 0x80070000u | (error & 0xffff) : Word(fail); }
}

// tom.h constants.
namespace tom {
enum : std::int32_t {
    no = 0, yes = -1, undefined = -9999999, toggle = -9999998, auto_color = -9999997, by_default = -9999996,
    suspend = -9999995, resume = -9999994,
    apply_now = 0, apply_later = 1, track = 2, cache = 3, apply_tmp = 4,
    character = 1, word = 2, sentence = 3, paragraph = 4, line = 5, story = 6, char_format = 13, para_format = 14,
    object = 16,
};
}

constexpr Guid ole_guid(Word low) {
    return {std::uint8_t(low), std::uint8_t(low >> 8), std::uint8_t(low >> 16), std::uint8_t(low >> 24),
            0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
}

// Guest vtables. The numbers are part of the service names.
enum class Table : unsigned {
    ole, document, services, unknown, site, window, inplace, selection, range, font, para, data, count
};

// A TOM property in the unit its getter reports: a long, points or a name.
struct Value {
    std::int32_t number{tom::undefined};
    float points{float(tom::undefined)};
    std::u16string name;
};

// The state of an ITextFont or ITextPara: a view of a range, a view with
// cached values, or a duplicate that has only values.
struct Format {
    bool duplicate{}, cached{}, deferred{};
    std::vector<Value> values;
    std::vector<float> tabs;
};

// The host side of a windowless control.
struct Windowless {
    Va host{};                                // ITextHost, not referenced
    Word style{};
    bool active{}, ui_active{};
    Rect area{};
    std::unique_ptr<offscreen::Surface> scratch;
    bool in_call{};
};

struct Node {
    enum class Kind { text, site, selection, range, font, para, data };
    Kind kind;
    Va base{};                                // one pointer-sized vtable slot per face
    Word refs{1};
    std::vector<Table> faces;
    std::shared_ptr<Text> text;
    Va outer{};                               // controlling IUnknown of an aggregate
    std::shared_ptr<Windowless> windowless;
    Span span;                                // range endpoints
    std::shared_ptr<Node> source;             // the range a font or paragraph belongs to
    Format format;
    std::vector<std::pair<Word, std::vector<std::uint8_t>>> formats;  // IDataObject contents

    std::optional<Va> face(Table table) const {
        for (std::size_t i = 0; i < faces.size(); ++i) if (faces[i] == table) return base + 8 * i;
        return {};
    }
};
using Ref = std::shared_ptr<Node>;

struct Services::Impl {
    Services& self;
    Hooks& hooks;
    std::map<Va, std::pair<Ref, Table>> faces;   // interface pointer -> object
    std::array<Va, std::size_t(Table::count)> tables{};
    unsigned rtf{};
    explicit Impl(Services& s, Hooks& h) : self(s), hooks(h) {}

    // Guest memory from the task allocator.
    Va allocate(Call& c, std::size_t bytes);
    void free(Call& c, Va address);
    struct Block {
        Impl& owner;
        Call& call;
        Va address;
        Block(Impl& o, Call& c, std::size_t bytes) : owner(o), call(c), address(o.allocate(c, bytes)) {}
        ~Block() { owner.free(call, address); }
        Block(const Block&) = delete;
        Block& operator=(const Block&) = delete;
    };

    // ---- objects (richedit_com.cpp)
    Va vtable(Call& c, Table table);
    Ref create(Call& c, Node::Kind kind, std::vector<Table> faces, std::shared_ptr<Text> text);
    Ref find(Va face) const;
    void drop(Call& c, const Ref& node);
    Word query(Call& c, const Ref& node, bool inner, Va iid, Va out);
    Va invoke(Call& c, const Ref& node, Table table, unsigned slot);
    Word automation(Call& c, Table table, unsigned slot);
    Va text_object(Call& c, const std::shared_ptr<Text>& text);
    Va bstr(Call& c, std::u16string_view text);
    static std::u16string string(Call& c, Va bstr);
    // Runs `work` with the control's host. CO_E_RELEASED without one.
    Word visit(Call& c, Text& text, const std::function<Word(Host&)>& work);

    Word ole(Call& c, const Ref& node, unsigned slot);
    Word insert_object(Call& c, Text& text, Va record);
    Word get_object(Call& c, Text& text, std::int32_t index, Va record, Word flags);
    Word site(Call& c, const Ref& node, unsigned slot);
    Word data(Call& c, const Ref& node, unsigned slot);
    Va data_object(Call& c, Text& text, std::size_t from, std::size_t to);
    Va global(Call& c, const void* data, std::size_t size);
    std::optional<std::vector<std::uint8_t>> contents(Call& c, Va handle);

    // ---- the Text Object Model (richedit_tom.cpp)
    Word document(Call& c, const Ref& node, unsigned slot);
    Word open(Call& c, Text& text, Host& host);
    Word save(Call& c, Text& text);
    Word range(Call& c, const Ref& node, unsigned slot);
    Word selection(Call& c, const Ref& node, unsigned slot);
    Word font(Call& c, const Ref& node, unsigned slot);
    Word para(Call& c, const Ref& node, unsigned slot);
    Va selection_object(Call& c, const std::shared_ptr<Text>& text);
    Ref range_object(Call& c, const std::shared_ptr<Text>& text, std::size_t from, std::size_t to);
    static std::pair<std::size_t, std::size_t> bounds(const Node& node);
    static bool set_bounds(Node& node, std::int64_t from, std::int64_t to);

    // ---- windowless controls (richedit_host.cpp)
    Va create_services(Call& c);
    Va services(Call& c, const Ref& node, unsigned slot);
    void visit_windowless(Call& c, const std::shared_ptr<Windowless>& window, Text& text,
                          const Control::Visitor& visitor, offscreen::Surface* canvas = nullptr,
                          std::optional<Rect> area = {});
    void host_properties(Call& c, Windowless& window, Text& text, Word mask, Word bits);
};

} // namespace transmute::win64::richedit
