#include "win64/media/core.hpp"

#include <algorithm>
#include <cstring>
#include <functional>

// Item monikers: names for objects in the running object table, where
// filter graphs of players are registered, and in containers.
namespace transmute::win64::media {
namespace {

constexpr Guid ole_guid(Dword n) { return guid(n, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}); }
constexpr Guid class_item_moniker = ole_guid(0x304), iid_item_container = ole_guid(0x11c);
constexpr Dword mk_no_prefix = 0x800401ee, mk_syntax = 0x800401e4, mk_reduced_to_self = 0x000401e2, mk_us = 0x000401e8, mk_need_generic = 0x800401e2,
                mk_unavailable = 0x800401e3, mk_not_bindable = 0x800401e8, stream_full = 0x80030070, stream_short = 0x80030109;

extern const Interface moniker_type, rot_data_type;

struct ItemMoniker : Object {
    std::optional<std::u16string> delimiter{u""};
    std::u16string item;
    std::vector<const Interface*> interfaces() const override { return {&moniker_type, &rot_data_type}; }
    Va query_other(Context& x, const Guid& id, Va out) override {
        if (id != class_item_moniker) return e_no_interface;
        x.memory.write(out, pointer(moniker_type));
        add_ref();
        return s_ok;
    }

    std::u16string name() const { return delimiter.value_or(u"") + item; }
    static char16_t upper(char16_t c) { return c >= u'a' && c <= u'z' ? char16_t(c - 32) : c; }
    static std::u16string upper(std::u16string s) {
        std::ranges::transform(s, s.begin(), [](char16_t c) { return upper(c); });
        return s;
    }
    // Of the two names only delimiters of one character do not count.
    std::u16string compared() const { return upper(delimiter.value_or(u"").size() > 1 ? name() : item); }

    // ---- IPersistStream: the names in the ANSI code page, followed by the
    // characters themselves where that loses some.

    static std::string saved(const std::u16string& s) {
        std::string out;
        const bool plain = std::ranges::all_of(s, [](char16_t c) { return c < 128; });
        for (const auto c : s) out += c < 128 ? char(c) : '?';
        out += '\0';
        if (!plain) out.append(reinterpret_cast<const char*>(s.data()), 2 * s.size());
        return out;
    }
    Va GetClassID(Context& x) { return x.put(1, class_item_moniker) ? s_ok : e_pointer; }
    Va IsDirty(Context&) { return s_false; }
    Va Save(Context& x) {
        std::string data;
        const auto add = [&](const std::string& s) {
            const auto size = Dword(s.size());
            data.append(reinterpret_cast<const char*>(&size), 4);
            data += s;
        };
        add(delimiter ? saved(*delimiter) : std::string());
        add(saved(item));
        const Scratch cells(x, data.size() + 8);
        x.memory.write(cells, Dword{});
        x.memory.write(cells + 8, data.data(), data.size());
        const auto hr = Dword(x.invoke(x.arg(1), 4, cells + 8, data.size(), cells));
        return failed(hr) ? hr : x.memory.read<Dword>(cells) == data.size() ? s_ok : stream_full;
    }
    Va Load(Context& x) {
        const auto from = Ptr::add(x, x.arg(1));
        const Scratch cells(x, 4096 + 8);
        const auto read = [&](std::string& out) -> Dword {
            const auto get = [&](Dword size) {
                x.memory.write(cells, Dword{});
                const auto hr = Dword(x.invoke(from.get(), 3, cells + 8, size, cells));
                return failed(hr) ? hr : x.memory.read<Dword>(cells) == size ? s_ok : stream_short;
            };
            if (const auto hr = get(4)) return hr;
            const auto size = x.memory.read<Dword>(cells + 8);
            if (size > 4096) return stream_short;
            if (size) if (const auto hr = get(size)) return hr;
            out.resize(size);
            x.memory.read(cells + 8, out.data(), size);
            return s_ok;
        };
        const auto text = [](const std::string& s) {
            const auto end = std::min(s.find('\0'), s.size());
            std::u16string out(s.begin(), s.begin() + std::ptrdiff_t(end));
            if (end + 2 < s.size()) { // the characters themselves
                out.resize((s.size() - end - 1) / 2);
                std::memcpy(out.data(), s.data() + end + 1, 2 * out.size());
            }
            return out;
        };
        std::string first, second;
        if (const auto hr = read(first)) return hr;
        if (const auto hr = read(second)) return hr;
        delimiter = first.empty() ? std::nullopt : std::optional(text(first));
        item = text(second);
        return s_ok;
    }
    Va GetSizeMax(Context& x) {
        // Room for both forms of each name, as Windows counts it.
        const auto both = [](std::size_t n) { return 4 * n + 4; };
        return x.put(1, Va(26 + both(item.size()) + (delimiter ? both(delimiter->size()) : 0))) ? s_ok : e_pointer;
    }

    // ---- IMoniker ----

    // How much time the program gives the container.
    static Dword speed(Context& x, Va bind) {
        enum { indefinite = 1, moderate, immediate };
        const Scratch options(x, 16); // BIND_OPTS
        x.memory.write(options, std::array<Dword, 4>{16});
        if (failed(Dword(x.invoke(bind, 7, options)))) return indefinite;
        const auto deadline = x.memory.read<Dword>(options + 12);
        return !deadline ? indefinite : deadline < 2500 ? immediate : moderate;
    }
    Dword container(Context& x, Ptr& out) {
        const Scratch cells(x, 24);
        x.memory.write(cells, iid_item_container);
        x.memory.write(cells + 16, Va{});
        const auto hr = Dword(x.invoke(x.arg(2), 8, x.arg(1), 0, cells, cells + 16));
        if (!failed(hr)) out = Ptr::take(x.memory.read<Va>(cells + 16));
        return hr;
    }
    Va named(Context& x, const std::function<Va(Va)>& use) const {
        const Scratch s(x, 2 * item.size() + 2);
        x.memory.write(s, item.c_str(), 2 * item.size() + 2);
        return use(s);
    }
    // Slot 6 is IOleItemContainer::GetObject, 7 GetObjectStorage.
    Va bind(Context& x, unsigned slot) {
        if (!x.arg(4)) return e_pointer;
        x.put(4, Va{});
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        const auto context = Ptr::add(x, x.arg(1));
        const auto id = x.arg(3), out = x.arg(4);
        const auto quick = speed(x, context.get());
        Ptr box;
        if (const auto hr = container(x, box); failed(hr)) return hr;
        return named(x, [&](Va text) { return Va(Dword(x.invoke(box.get(), slot, text, quick, context.get(), id, out))); });
    }
    Va BindToObject(Context& x) { return bind(x, 6); }
    Va BindToStorage(Context& x) { return bind(x, 7); }
    Va Reduce(Context& x) {
        if (!x.arg(4)) return e_pointer;
        x.add_ref(x.arg(0));
        x.put(4, x.arg(0));
        return mk_reduced_to_self;
    }
    Va ComposeWith(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_invalid_arg;
        x.put(3, Va{});
        return x.u32(2) ? mk_need_generic : e_not_impl; // there are no composite monikers
    }
    Va Enum(Context& x) { return x.put(2, Va{}) ? s_ok : e_invalid_arg; }
    Va IsEqual(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        const auto other = x.core.as<ItemMoniker>(x.arg(1));
        return other && other->compared() == compared() ? s_ok : s_false;
    }
    Va Hash(Context& x) {
        Dword h = 0;
        for (const auto c : item) h = h * 3 ^ upper(c);
        return x.put(1, h) ? s_ok : e_pointer;
    }
    Va IsRunning(Context& x) {
        const auto newly = x.arg(3);
        if (!x.arg(1)) return e_invalid_arg;
        const auto context = Ptr::add(x, x.arg(1));
        if (x.arg(2)) {
            Ptr box;
            if (const auto hr = container(x, box); failed(hr)) return hr;
            return named(x, [&](Va text) { return Va(Dword(x.invoke(box.get(), 8, text))); });
        }
        if (newly) return Dword(x.invoke(newly, 13, pointer(moniker_type))) == s_ok ? s_ok : s_false;
        Ptr table;
        if (const auto hr = running(x, context.get(), table); failed(hr)) return hr;
        return Dword(x.invoke(table.get(), 5, pointer(moniker_type)));
    }
    static Dword running(Context& x, Va context, Ptr& table) {
        const Scratch cell(x, 8);
        x.memory.write(cell, Va{});
        const auto hr = Dword(x.invoke(context, 8, cell));
        if (!failed(hr)) table = Ptr::take(x.memory.read<Va>(cell));
        return hr;
    }
    Va GetTimeOfLastChange(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_invalid_arg;
        if (x.arg(2)) return mk_unavailable;
        Ptr table;
        if (const auto hr = running(x, x.arg(1), table); failed(hr)) return hr;
        return Dword(x.invoke(table.get(), 8, pointer(moniker_type), x.arg(3)));
    }
    Va Inverse(Context& x) { return x.put(1, Va{}) ? e_not_impl : e_invalid_arg; } // no anti-monikers
    Va CommonPrefixWith(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        x.put(2, Va{});
        const auto other = x.core.as<ItemMoniker>(x.arg(1));
        if (!other || other->compared() != compared()) return mk_no_prefix;
        x.add_ref(x.arg(0));
        x.put(2, x.arg(0));
        return mk_us;
    }
    Va RelativePathTo(Context& x) {
        if (!x.arg(2)) return e_invalid_arg;
        x.put(2, Va{});
        return x.arg(1) ? mk_not_bindable : e_invalid_arg;
    }
    Va GetDisplayName(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_invalid_arg;
        x.put(3, x.task_string(name()));
        return s_ok;
    }
    Va ParseDisplayName(Context& x) {
        if (!x.arg(1) || !x.arg(3) || !x.arg(4) || !x.arg(5)) return e_invalid_arg;
        x.put(5, Va{});
        if (!x.arg(2)) return mk_syntax;
        const auto context = Ptr::add(x, x.arg(1));
        const auto rest = x.arg(3), eaten = x.arg(4), out = x.arg(5);
        const auto quick = speed(x, context.get());
        Ptr box;
        if (const auto hr = container(x, box); failed(hr)) return hr;
        // The object itself knows the names in it.
        const Scratch cells(x, 24);
        x.memory.write(cells, ole_guid(0x11a)); // IParseDisplayName
        x.memory.write(cells + 16, Va{});
        const auto hr = Dword(named(x, [&](Va text) { return Va(Dword(x.invoke(box.get(), 6, text, quick, context.get(), cells, cells + 16))); }));
        if (failed(hr)) return hr;
        const auto parser = Ptr::take(x.memory.read<Va>(cells + 16));
        return parser ? Va(Dword(x.invoke(parser.get(), 3, context.get(), rest, eaten, out))) : Va(mk_not_bindable);
    }
    Va IsSystemMoniker(Context& x) { return x.put(1, Dword{4}) ? s_ok : e_invalid_arg; } // MKSYS_ITEMMONIKER

    // ---- IROTData ----

    Va GetComparisonData(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_invalid_arg;
        const auto text = upper(name());
        const auto size = Dword(16 + 2 * text.size() + 2);
        if (x.u32(2) < size) return x.put(3, Dword{}), e_out_of_memory;
        x.put(1, class_item_moniker);
        x.memory.write(x.arg(1) + 16, text.c_str(), size - 16);
        x.put(3, size);
        return s_ok;
    }
};
constexpr Method moniker_methods[] = {
    MEDIA_METHOD(ItemMoniker, GetClassID), MEDIA_METHOD(ItemMoniker, IsDirty), MEDIA_METHOD(ItemMoniker, Load), MEDIA_METHOD(ItemMoniker, Save),
    MEDIA_METHOD(ItemMoniker, GetSizeMax), MEDIA_METHOD(ItemMoniker, BindToObject), MEDIA_METHOD(ItemMoniker, BindToStorage), MEDIA_METHOD(ItemMoniker, Reduce),
    MEDIA_METHOD(ItemMoniker, ComposeWith), MEDIA_METHOD(ItemMoniker, Enum), MEDIA_METHOD(ItemMoniker, IsEqual), MEDIA_METHOD(ItemMoniker, Hash),
    MEDIA_METHOD(ItemMoniker, IsRunning), MEDIA_METHOD(ItemMoniker, GetTimeOfLastChange), MEDIA_METHOD(ItemMoniker, Inverse), MEDIA_METHOD(ItemMoniker, CommonPrefixWith),
    MEDIA_METHOD(ItemMoniker, RelativePathTo), MEDIA_METHOD(ItemMoniker, GetDisplayName), MEDIA_METHOD(ItemMoniker, ParseDisplayName), MEDIA_METHOD(ItemMoniker, IsSystemMoniker)};
constexpr std::span<const Method> all{moniker_methods};
constexpr Interface persist_type{"ItemPersist", ole_guid(0x10c), nullptr, all.subspan(0, 1)};
constexpr Interface persist_stream_type{"ItemPersistStream", ole_guid(0x109), &persist_type, all.subspan(1, 4)};
constexpr Interface moniker_type{"ItemMoniker", ole_guid(0x0f), &persist_stream_type, all.subspan(5)};
constexpr Method rot_data_methods[] = {MEDIA_METHOD(ItemMoniker, GetComparisonData)};
constexpr Interface rot_data_type{"ItemROTData", guid(0xf29f6bc0, 0x5021, 0x11ce, {0xaa, 0x15, 0x00, 0x00, 0x69, 0x01, 0x29, 0x3f}), nullptr, rot_data_methods};

Va create_item_moniker(Context& x) {
    if (!x.arg(2)) return e_invalid_arg;
    x.put(2, Va{});
    const auto m = x.core.make<ItemMoniker>();
    m->delimiter = x.arg(0) ? std::optional(x.text(x.arg(0), true)) : std::nullopt;
    if (x.arg(1)) m->item = x.text(x.arg(1), true);
    return x.give(x.arg(2), m, moniker_type);
}

constexpr Export exports[] = {{"ole32.dll", "CreateItemMoniker", create_item_moniker}};

} // namespace

std::span<const Export> item_moniker_exports() { return exports; }
std::span<const Class> item_moniker_classes() {
    static constexpr Class classes[] = {{class_item_moniker, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<ItemMoniker>(); }, false}};
    return classes;
}

} // namespace transmute::win64::media
