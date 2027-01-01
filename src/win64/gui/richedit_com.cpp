#include "win64/gui/richedit_objects.hpp"

#include <charconv>
#include <set>

namespace transmute::win64::richedit {
namespace {

constexpr std::string_view prefix = "RichEdit.";

// Releases the USER lock while another subsystem runs: it may take its own
// lock and then call into USER.
struct Unlocked {
    Callout* owner = active_callout;
    unsigned token{};
    Unlocked() { if (owner) { active_callout = nullptr; token = owner->leave(); } }
    ~Unlocked() { if (owner) { owner->enter(token); active_callout = owner; } }
    Unlocked(const Unlocked&) = delete;
    Unlocked& operator=(const Unlocked&) = delete;
};

constexpr std::array<unsigned, std::size_t(Table::count)> slots{19, 50, 21, 3, 9, 5, 15, 68, 58, 62, 55, 12};

constexpr Guid iid_unknown = ole_guid(0), iid_dispatch = ole_guid(0x00020400), iid_rich_ole = ole_guid(0x00020d00),
               iid_client_site = ole_guid(0x118), iid_window = ole_guid(0x114), iid_inplace = ole_guid(0x119),
               iid_data = ole_guid(0x10e);
// {01c25500-4268-11d1-883a-3c8b00c10000}
constexpr Guid iid_document2_old{0x00, 0x55, 0xc2, 0x01, 0x68, 0x42, 0xd1, 0x11,
                                 0x88, 0x3a, 0x3c, 0x8b, 0x00, 0xc1, 0x00, 0x00};
// {8d33f740-cf58-11ce-a89d-00aa006cadc5}
constexpr Guid iid_text_services{0x40, 0xf7, 0x33, 0x8d, 0x58, 0xcf, 0xce, 0x11,
                                 0xa8, 0x9d, 0x00, 0xaa, 0x00, 0x6c, 0xad, 0xc5};

} // namespace

Services::Services() = default;
Services::~Services() = default;
Services::Impl& Services::ensure() {
    if (!impl_) impl_ = std::make_unique<Impl>(*this, hooks_);
    return *impl_;
}
void Services::bind(Hooks hooks) { hooks_ = std::move(hooks); }
bool Services::supports(std::string_view name) { return name.starts_with(prefix) || name == "CreateTextServices"; }

Va Services::system(Call& c, std::string_view name, std::initializer_list<Va> args) {
    if (!hooks_.system) return 0;
    Unlocked unlocked;
    return hooks_.system(c, name, {args.begin(), args.size()});
}

Va Services::method(Call& c, Va object, unsigned slot, std::initializer_list<Va> args) {
    const Va target = c.memory.read<Va>(c.memory.read<Va>(object) + Va(slot) * 8);
    if (args.size() < 16) {
        std::array<Va, 16> stack;
        stack[0] = object;
        std::copy(args.begin(), args.end(), stack.begin() + 1);
        return c.callback(target, std::span<const Va>(stack.data(), args.size() + 1));
    }
    std::vector<Va> list;
    list.reserve(args.size() + 1);
    list.push_back(object);
    list.insert(list.end(), args);
    return c.callback(target, list);
}

// ------------------------------------------------------------------ objects

Va Services::Impl::allocate(Call& c, std::size_t bytes) {
    const Va address = self.system(c, "CoTaskMemAlloc", {Va(std::max<std::size_t>(bytes, 1))});
    if (!address) throw std::bad_alloc();
    static constexpr std::array<std::uint8_t, 256> zero{};
    for (std::size_t offset = 0; offset < bytes; ) {
        const auto chunk = std::min(bytes - offset, zero.size());
        c.memory.write(address + offset, zero.data(), chunk);
        offset += chunk;
    }
    return address;
}

void Services::Impl::free(Call& c, Va address) { if (address) self.system(c, "CoTaskMemFree", {address}); }

Va Services::Impl::vtable(Call& c, Table table) {
    auto& address = tables[std::size_t(table)];
    if (address) return address;
    std::vector<Va> methods;
    for (unsigned i = 0; i < slots[std::size_t(table)]; ++i)
        methods.push_back(hooks.service(std::string(prefix) + std::to_string(unsigned(table)) + "." + std::to_string(i)));
    const Va fresh = allocate(c, methods.size() * 8);
    c.memory.write(fresh, methods.data(), methods.size() * 8);
    return address = fresh;
}

Ref Services::Impl::create(Call& c, Node::Kind kind, std::vector<Table> tables_of, std::shared_ptr<Text> text) {
    auto node = std::make_shared<Node>();
    node->kind = kind;
    node->faces = std::move(tables_of);
    node->text = std::move(text);
    std::vector<Va> vtables;
    for (auto table : node->faces) vtables.push_back(vtable(c, table));
    node->base = allocate(c, vtables.size() * 8);
    c.memory.write(node->base, vtables.data(), vtables.size() * 8);
    for (std::size_t i = 0; i < node->faces.size(); ++i) faces[node->base + 8 * i] = {node, node->faces[i]};
    return node;
}

Ref Services::Impl::find(Va face) const {
    const auto it = faces.find(face);
    return it == faces.end() ? nullptr : it->second.first;
}

// Releases one reference; the last one destroys the object.
void Services::Impl::drop(Call& c, const Ref& node) {
    if (!node->refs || --node->refs) return;
    for (std::size_t i = 0; i < node->faces.size(); ++i) faces.erase(node->base + 8 * i);
    if (node->kind == Node::Kind::range) std::erase(node->text->doc.spans, &node->span);
    if (node->source) drop(c, std::exchange(node->source, nullptr));
    if (node->kind == Node::Kind::text && node->windowless) {
        node->text->com_object = 0;           // the control never held a reference
        self.detach(c, *node->text);
    }
    free(c, node->base);
}

void Services::detach(Call& c, Control::Impl& text) {
    if (text.detached) return;
    text.detached = true;
    text.enter = nullptr;
    if (impl_) {
        for (auto* held : {&text.com_selection, &text.com_object})
            if (const Va face = std::exchange(*held, 0))
                if (auto node = impl_->find(face)) impl_->drop(c, node);
    } else {
        text.com_selection = 0;
        text.com_object = 0;
    }
    if (const Va file = std::exchange(text.file, 0)) system(c, "CloseHandle", {file});
    auto objects = std::exchange(text.objects, {});
    for (const auto& [key, object] : objects)
        for (const Va held : {object.object, object.storage, object.site}) if (held) method(c, held, 2);
    if (const Va callback = std::exchange(text.ole_callback, 0)) method(c, callback, 2);
}

void Services::collect(Call& c, Control::Impl& text) {
    if (text.objects.empty()) return;
    std::set<Word> used;
    std::vector<char> seen(text.doc.char_table.size());
    auto scan = [&](const std::vector<std::uint16_t>& chars) {
        for (auto index : chars)
            if (!std::exchange(seen[index], 1))
                if (const auto key = text.doc.char_table[index].object) used.insert(key);
    };
    scan(text.doc.chars);
    for (const auto& change : text.undo) scan(change.chars);
    for (const auto& change : text.redo) scan(change.chars);
    std::vector<Va> released;
    for (auto it = text.objects.begin(); it != text.objects.end();) {
        if (used.contains(it->first)) { ++it; continue; }
        for (const Va held : {it->second.object, it->second.storage, it->second.site})
            if (held) released.push_back(held);
        it = text.objects.erase(it);
    }
    for (const Va held : released) method(c, held, 2);
}

Va Services::Impl::text_object(Call& c, const std::shared_ptr<Text>& text) {
    if (!text->com_object) {
        const auto node = create(c, Node::Kind::text, {Table::ole, Table::document}, text);
        text->com_object = node->base;        // the control's own reference
    }
    return text->com_object;
}

Va Services::ole_interface(Call& c, const std::shared_ptr<Control::Impl>& text) {
    if (text->detached) return 0;
    auto& impl = ensure();
    const Va face = impl.text_object(c, text);
    ++impl.find(face)->refs;
    return face;
}

Word Services::Impl::query(Call& c, const Ref& node, bool inner, Va iid, Va out) {
    if (!out) return hr::pointer;
    auto& m = c.memory;
    m.write<Va>(out, 0);
    if (!iid) return hr::invalid;
    const auto id = m.read<Guid>(iid);
    using Kind = Node::Kind;
    if (id == iid_unknown) {
        // One identity per object: an aggregate reports its outer unknown.
        if (node->outer && !inner) return Word(self.method(c, node->outer, 0, {iid, out}));
        const auto face = node->face(Table::unknown).value_or(node->base);
        ++node->refs;
        m.write(out, face);
        return hr::ok;
    }
    std::optional<Va> face;
    switch (node->kind) {
    case Kind::text:
        if (id == iid_rich_ole) face = node->face(Table::ole);
        else if (id == tom_iid(tom_document) || id == iid_document2_old || id == iid_dispatch)
            face = node->face(Table::document);
        else if (id == iid_text_services) face = node->face(Table::services);
        break;
    case Kind::site:
        if (id == iid_client_site) face = node->face(Table::site);
        else if (id == iid_window) face = node->face(Table::window);
        else if (id == iid_inplace) face = node->face(Table::inplace);
        break;
    case Kind::selection:
        if (id == tom_iid(tom_selection) || id == tom_iid(tom_range) || id == iid_dispatch) face = node->base;
        break;
    case Kind::range: if (id == tom_iid(tom_range) || id == iid_dispatch) face = node->base; break;
    case Kind::font: if (id == tom_iid(tom_font) || id == iid_dispatch) face = node->base; break;
    case Kind::para: if (id == tom_iid(tom_para) || id == iid_dispatch) face = node->base; break;
    case Kind::data: if (id == iid_data) face = node->base; break;
    }
    if (!face) {
        // Other interfaces of an aggregate belong to its outer object.
        if (node->outer && !inner) return Word(self.method(c, node->outer, 0, {iid, out}));
        return hr::no_interface;
    }
    if (node->outer) self.method(c, node->outer, 1);
    else ++node->refs;
    m.write(out, *face);
    return hr::ok;
}

Va Services::dispatch(std::string_view name, Call& c) {
    try {
        if (name == "CreateTextServices") return ensure().create_services(c);
        name.remove_prefix(prefix.size());
        unsigned table{}, slot{};
        const auto end = name.data() + name.size();
        const auto first = std::from_chars(name.data(), end, table);
        if (first.ec != std::errc{} || first.ptr == end || std::from_chars(first.ptr + 1, end, slot).ec != std::errc{} ||
            table >= unsigned(Table::count))
            return hr::invalid;
        if (!impl_) return slot == 1 || slot == 2 ? 0 : hr::invalid;
        const auto it = impl_->faces.find(c.arg(0));
        if (it == impl_->faces.end()) return slot == 1 || slot == 2 ? 0 : hr::invalid;
        const Ref node = it->second.first;    // pinned across callbacks
        return impl_->invoke(c, node, it->second.second, slot);
    } catch (const std::bad_alloc&) { return hr::no_memory; }
}

Va Services::Impl::invoke(Call& c, const Ref& node, Table table, unsigned slot) {
    const bool inner = table == Table::unknown || !node->outer;
    if (slot == 0) return query(c, node, inner, c.arg(1), c.arg(2));
    if (slot == 1) return inner ? ++node->refs : self.method(c, node->outer, 1);
    if (slot == 2) {
        if (!inner) return self.method(c, node->outer, 2);
        const auto left = node->refs - 1;
        drop(c, node);
        return left;
    }
    const bool dual = table == Table::document || (table >= Table::selection && table <= Table::para);
    if (dual && slot < 7) return automation(c, table, slot);
    switch (table) {
    case Table::ole: return ole(c, node, slot);
    case Table::document: return document(c, node, slot);
    case Table::services: return services(c, node, slot);
    case Table::site: case Table::window: case Table::inplace: return site(c, node, table == Table::site ? slot : slot + 100);
    case Table::selection: return slot < 58 ? range(c, node, slot) : selection(c, node, slot);
    case Table::range: return range(c, node, slot);
    case Table::font: return font(c, node, slot);
    case Table::para: return para(c, node, slot);
    case Table::data: return data(c, node, slot);
    default: return hr::not_implemented;
    }
}

// IDispatch over the TOM type library. ITypeInfo::Invoke comes back through
// the vtable, so early and late bound callers run the same code.
Word Services::Impl::automation(Call& c, Table table, unsigned slot) {
    auto& m = c.memory;
    const auto type = table == Table::document ? tom_document : table == Table::selection ? tom_selection :
                      table == Table::range ? tom_range : table == Table::font ? tom_font : tom_para;
    if (slot == 3) {
        if (!c.arg(1)) return hr::invalid;
        m.write<Word>(c.arg(1), 1);
        return hr::ok;
    }
    if (slot == 4) {
        if (!c.arg(3)) return hr::invalid;
        m.write<Va>(c.arg(3), 0);
        if (Word(c.arg(1))) return 0x8002000bu; // DISP_E_BADINDEX
        const Va info = hooks.type_info ? hooks.type_info(c, type) : 0;
        if (!info) return hr::fail;
        m.write(c.arg(3), info);
        return hr::ok;
    }
    const std::array<Va, 9> args{c.arg(0), c.arg(1), c.arg(2), c.arg(3), c.arg(4), c.arg(5),
                                 slot == 6 ? c.arg(6) : 0, slot == 6 ? c.arg(7) : 0, slot == 6 ? c.arg(8) : 0};
    const Va info = hooks.type_info ? hooks.type_info(c, type) : 0;
    if (!info) return hr::fail;
    const auto result = slot == 5
        ? Word(self.method(c, info, 10, {args[2], args[3], args[5]}))
        : Word(self.method(c, info, 11, {args[0], args[1], Va(std::uint16_t(args[4])), args[5], args[6], args[7], args[8]}));
    self.method(c, info, 2);
    return result;
}

Va Services::Impl::bstr(Call& c, std::u16string_view text) {
    const Va address = self.system(c, "SysAllocStringLen", {0, Va(text.size())});
    if (!address) throw std::bad_alloc();
    if (!text.empty()) c.memory.write(address, text.data(), text.size() * 2);
    return address;
}

std::u16string Services::Impl::string(Call& c, Va bstr) {
    if (!bstr) return {};
    std::u16string text(c.memory.read<Word>(bstr - 4) / 2, u'\0');
    if (!text.empty()) c.memory.read(bstr, text.data(), text.size() * 2);
    return text;
}

Word Services::Impl::visit(Call& c, Text& text, const std::function<Word(Host&)>& work) {
    if (text.detached || !text.enter) return hr::released;
    Word result = hr::released;
    const auto enter = text.enter;            // detaching inside clears it
    enter(c, [&](Host& host) {
        result = work(host);
        text.settle(host);
    });
    return result;
}

// ------------------------------------------------------------- IRichEditOle

namespace {
// REOBJECT for x64.
struct Record {
    Word size; std::int32_t cp;
    Guid clsid;
    Va object, storage, site;
    std::int32_t width, height;
    Word aspect, flags, user, pad;
};
static_assert(sizeof(Record) == 72 && offsetof(Record, object) == 24 && offsetof(Record, width) == 48);
constexpr std::int32_t use_selection = -1, use_position = -2;
}

Word Services::Impl::insert_object(Call& c, Text& text, Va address) {
    if (!address) return hr::invalid;
    auto record = c.memory.read<Record>(address);
    if (record.size != sizeof(Record)) return hr::invalid;
    if (text.ole_callback) {
        // The application may refuse the object.
        Block clsid(*this, c, 16);
        c.memory.write(clsid.address, record.clsid);
        const auto answer = Word(self.method(c, text.ole_callback, 6,
                                             {clsid.address, record.storage, Va(std::int64_t(use_selection))}));
        if (answer) return answer;
        record.clsid = c.memory.read<Guid>(clsid.address);
        if (text.detached) return hr::released;
    }
    if (!record.width && !record.height && record.object) {
        Block extent(*this, c, 8);            // IOleObject::GetExtent
        if (!Word(self.method(c, record.object, 18, {record.aspect, extent.address}))) {
            record.width = c.memory.read<std::int32_t>(extent.address);
            record.height = c.memory.read<std::int32_t>(extent.address + 4);
        }
    }
    return visit(c, text, [&](Host& host) -> Word {
        if (text.read_only()) return hr::denied;
        for (const Va held : {record.object, record.storage, record.site}) if (held) self.method(c, held, 1);
        const auto key = text.next_object++;
        text.objects[key] = {record.clsid, record.object, record.storage, record.site,
                             record.width, record.height, record.aspect, record.flags, record.user};
        auto format = text.insertion_format();
        format.object = key;
        const char16_t mark = 0xfffc;
        const std::u16string_view content(&mark, 1);
        if (record.cp == use_selection) text.replace_selection(content, true, 0, false, &host, format);
        else {
            const auto at = std::min<std::size_t>(std::size_t(std::max(0, record.cp)), text.doc.size());
            text.edit_range(host, at, at, content, 0, format);
        }
        if (record.site && record.object) self.method(c, record.object, 3, {record.site}); // SetClientSite
        text.after_change(host, true);
        return hr::ok;
    });
}

Word Services::Impl::get_object(Call& c, Text& text, std::int32_t index, Va address, Word flags) {
    if (!address) return hr::invalid;
    auto record = c.memory.read<Record>(address);
    if (record.size != sizeof(Record)) return hr::invalid;
    const auto& doc = text.doc;
    auto key_at = [&](std::size_t p) -> Word { return p < doc.size() ? text.char_at(p).object : 0; };
    std::size_t at = doc.size();
    if (index == use_selection) at = text.start();
    else if (index == use_position) at = record.cp < 0 ? doc.size() : std::size_t(record.cp);
    else if (index >= 0) {
        std::int32_t n = 0;
        for (std::size_t p = 0; p < doc.size(); ++p)
            if (key_at(p) && n++ == index) { at = p; break; }
    }
    const auto it = text.objects.find(key_at(at));
    if (!key_at(at) || it == text.objects.end()) return hr::invalid;
    const auto& object = it->second;
    record = {sizeof(Record), std::int32_t(at), object.clsid, flags & 1 ? object.object : 0,
              flags & 2 ? object.storage : 0, flags & 4 ? object.site : 0, object.width, object.height,
              object.aspect, object.flags, object.user, 0};
    for (const Va held : {record.object, record.storage, record.site}) if (held) self.method(c, held, 1);
    c.memory.write(address, record);
    return hr::ok;
}

Word Services::Impl::ole(Call& c, const Ref& node, unsigned slot) {
    auto& text = *node->text;
    auto& m = c.memory;
    auto count = [&](bool links) {
        Word n = 0;
        for (std::size_t p = 0; p < text.doc.size(); ++p)
            if (const auto key = text.char_at(p).object; key && text.objects.contains(key))
                n += !links || (text.objects.at(key).flags & 0x400000); // REO_LINK
        return n;
    };
    auto selected = [&](std::int32_t index) -> Text::Embedded* {
        std::int32_t n = 0;
        for (std::size_t p = 0; p < text.doc.size(); ++p)
            if (const auto key = text.char_at(p).object)
                if (index == use_selection ? p >= text.start() && p < text.end() : n++ == index) {
                    const auto it = text.objects.find(key);
                    return it == text.objects.end() ? nullptr : &it->second;
                }
        return nullptr;
    };
    switch (slot) {
    case 3: // GetClientSite
        if (!c.arg(1)) return hr::invalid;
        m.write<Va>(c.arg(1), 0);
        if (text.detached) return hr::released;
        m.write(c.arg(1), create(c, Node::Kind::site, {Table::site, Table::window, Table::inplace}, node->text)->base);
        return hr::ok;
    case 4: return text.detached ? 0 : count(false);
    case 5: return text.detached ? 0 : count(true);
    case 6: return text.detached ? hr::released
                                 : get_object(c, text, std::int32_t(c.arg(1)), c.arg(2), Word(c.arg(3)));
    case 7: return insert_object(c, text, c.arg(1));
    case 11: { // SetLinkAvailable
        auto* object = selected(std::int32_t(c.arg(1)));
        if (!object) return hr::invalid;
        object->flags = Word(c.arg(2)) ? object->flags | 0x800000 : object->flags & ~0x800000u;
        return hr::ok;
    }
    case 12: { // SetDvaspect
        auto* object = selected(std::int32_t(c.arg(1)));
        if (!object) return hr::invalid;
        object->aspect = Word(c.arg(2));
        text.changed();
        return hr::ok;
    }
    case 13: { // HandsOffStorage
        auto* object = selected(std::int32_t(c.arg(1)));
        if (!object) return hr::invalid;
        if (const Va storage = std::exchange(object->storage, 0)) self.method(c, storage, 2);
        return hr::ok;
    }
    case 14: { // SaveCompleted
        auto* object = selected(std::int32_t(c.arg(1)));
        if (!object) return hr::invalid;
        const Va storage = c.arg(2);
        const Va previous = std::exchange(object->storage, storage);
        if (storage) self.method(c, storage, 1);
        if (previous) self.method(c, previous, 2);
        return hr::ok;
    }
    case 15: return hr::ok;                   // InPlaceDeactivate: nothing is ever active in place
    case 16: return hr::ok;                   // ContextSensitiveHelp
    case 17: { // GetClipboardData(chrg, reco, out)
        if (!c.arg(3)) return hr::invalid;
        m.write<Va>(c.arg(3), 0);
        if (text.detached) return hr::released;
        std::size_t from = text.start(), to = text.end();
        if (c.arg(1)) {
            const auto range = m.read<std::array<std::int32_t, 2>>(c.arg(1));
            from = std::min<std::size_t>(std::size_t(std::max(0, range[0])), text.doc.size());
            to = range[1] < 0 ? text.doc.size() : std::min<std::size_t>(std::size_t(range[1]), text.doc.size());
        }
        m.write(c.arg(3), data_object(c, text, from, std::max(from, to)));
        return hr::ok;
    }
    default: return hr::not_implemented;
    }
}

// IOleClientSite, and IOleWindow and IOleInPlaceSite (slot + 100).
Word Services::Impl::site(Call& c, const Ref& node, unsigned slot) {
    auto& text = *node->text;
    if (slot == 103) { // GetWindow
        if (!c.arg(1)) return hr::invalid;
        const Va out = c.arg(1);
        return visit(c, text, [&](Host& host) -> Word { c.memory.write(out, host.hwnd); return hr::ok; });
    }
    return hr::not_implemented;
}

// -------------------------------------------------- IDataObject and clipboard

Va Services::Impl::global(Call& c, const void* data, std::size_t size) {
    const Va handle = self.system(c, "GlobalAlloc", {0x42, Va(size)}); // GMEM_MOVEABLE | GMEM_ZEROINIT
    if (!handle) return 0;
    if (const Va address = self.system(c, "GlobalLock", {handle})) {
        if (size) c.memory.write(address, data, size);
        self.system(c, "GlobalUnlock", {handle});
    }
    return handle;
}

std::optional<std::vector<std::uint8_t>> Services::Impl::contents(Call& c, Va handle) {
    const Va address = handle ? self.system(c, "GlobalLock", {handle}) : 0;
    if (!address) return {};
    std::vector<std::uint8_t> bytes(self.system(c, "GlobalSize", {handle}));
    if (!bytes.empty()) c.memory.read(address, bytes.data(), bytes.size());
    self.system(c, "GlobalUnlock", {handle});
    return bytes;
}

Va Services::Impl::data_object(Call& c, Text& text, std::size_t from, std::size_t to) {
    const auto node = create(c, Node::Kind::data, {Table::data}, nullptr);
    auto plain = text.plain(from, to, !text.legacy);
    plain.push_back(0);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(plain.data());
    node->formats.push_back({13, {bytes, bytes + plain.size() * 2}});
    const auto rich = rtf::write(text.doc, from, to, text.default_format);
    std::vector<std::uint8_t> stream(rich.begin(), rich.end());
    stream.push_back(0);
    node->formats.push_back({self.rtf_format(c), std::move(stream)});
    return node->base;
}

Word Services::Impl::data(Call& c, const Ref& node, unsigned slot) {
    auto& m = c.memory;
    struct FormatEtc { std::uint16_t format, pad16; Word pad; Va device; Word aspect; std::int32_t index; Word media, tail; };
    static_assert(sizeof(FormatEtc) == 32);
    auto match = [&](Va address) -> const std::vector<std::uint8_t>* {
        const auto wanted = m.read<FormatEtc>(address);
        if (wanted.aspect != 1 || !(wanted.media & 1)) return nullptr;
        for (const auto& [format, bytes] : node->formats) if (format == wanted.format) return &bytes;
        return nullptr;
    };
    switch (slot) {
    case 3: { // GetData
        if (!c.arg(1) || !c.arg(2)) return hr::invalid;
        const auto* bytes = match(c.arg(1));
        if (!bytes) return hr::bad_format;
        const Va handle = global(c, bytes->data(), bytes->size());
        if (!handle) return hr::no_memory;
        m.write(c.arg(2), std::array<Va, 3>{1, handle, 0}); // TYMED_HGLOBAL
        return hr::ok;
    }
    case 5: return !c.arg(1) ? hr::invalid : match(c.arg(1)) ? hr::ok : hr::bad_format;
    case 8: { // EnumFormatEtc
        if (!c.arg(2)) return hr::invalid;
        m.write<Va>(c.arg(2), 0);
        if (Word(c.arg(1)) != 1) return hr::not_implemented;
        std::vector<FormatEtc> list;
        for (const auto& [format, bytes] : node->formats) list.push_back({std::uint16_t(format), 0, 0, 0, 1, -1, 1, 0});
        Block block(*this, c, list.size() * sizeof(FormatEtc));
        m.write(block.address, list.data(), list.size() * sizeof(FormatEtc));
        return Word(self.system(c, "SHCreateStdEnumFmtEtc", {Va(list.size()), block.address, c.arg(2)}));
    }
    case 9: case 10: case 11: return 0x80040003u; // OLE_E_ADVISENOTSUPPORTED
    default: return hr::not_implemented;
    }
}

unsigned Services::rtf_format(Call& c) {
    auto& impl = ensure();
    if (!impl.rtf) {
        constexpr std::u16string_view name = u"Rich Text Format";
        Impl::Block block(impl, c, (name.size() + 1) * 2);
        c.memory.write(block.address, name.data(), name.size() * 2);
        impl.rtf = unsigned(system(c, "RegisterClipboardFormatW", {block.address}));
    }
    return impl.rtf;
}

bool Services::copy(Call& c, Va window, std::u16string_view text, std::string_view rtf) {
    auto& impl = ensure();
    const auto rich = rtf.empty() ? 0 : rtf_format(c);
    if (!system(c, "OpenClipboard", {window})) return false;
    system(c, "EmptyClipboard", {});
    std::u16string wide(text);
    bool done = false;
    if (const Va handle = impl.global(c, wide.c_str(), (wide.size() + 1) * 2))
        done = system(c, "SetClipboardData", {13, handle}) != 0;
    if (rich) {
        const std::string bytes(rtf);
        if (const Va handle = impl.global(c, bytes.c_str(), bytes.size() + 1))
            system(c, "SetClipboardData", {rich, handle});
    }
    system(c, "CloseClipboard", {});
    return done;
}

Services::Pasted Services::paste(Call& c, Va window, unsigned format) {
    auto& impl = ensure();
    Pasted result;
    const auto rich = rtf_format(c);
    if (!system(c, "OpenClipboard", {window})) return result;
    if (!format || format == rich)
        if (auto bytes = impl.contents(c, system(c, "GetClipboardData", {rich}))) {
            std::string text(bytes->begin(), bytes->end());
            text.resize(std::min(text.size(), text.find('\0')));
            result.rtf = std::move(text);
        }
    if (!format || format == 13 || format == 1)
        if (auto bytes = impl.contents(c, system(c, "GetClipboardData", {13}))) {
            std::u16string text(bytes->size() / 2, u'\0');
            std::memcpy(text.data(), bytes->data(), text.size() * 2);
            text.resize(std::min(text.size(), text.find(u'\0')));
            result.text = std::move(text);
        }
    system(c, "CloseClipboard", {});
    return result;
}

bool Services::can_paste(Call& c, bool rich, unsigned format) {
    const auto rtf = rtf_format(c);
    for (const unsigned candidate : {13u, 1u, rich ? rtf : 13u})
        if ((!format || format == candidate) && system(c, "IsClipboardFormatAvailable", {candidate})) return true;
    return false;
}

} // namespace transmute::win64::richedit
