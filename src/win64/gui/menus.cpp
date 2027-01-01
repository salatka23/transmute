#include "win64/gui/menus.hpp"

#include "win64/gui/message_acp.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/resources.hpp"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using Short = std::uint16_t;
constexpr Word by_position = 0x400, popup = 0x10, separator = 0x800;
constexpr Word checked = 8, disabled = 3, owner_draw = 0x100, bitmap = 4;
constexpr Word type_bits = 0x6b64, state_bits = 0x108b;
constexpr Word missing = 0xffffffff;
constexpr unsigned max_depth = 64;
constexpr Va max_template = 16u << 20;

struct Item {
    Word type{}, state{}, id{};
    Va submenu{}, checked_bitmap{}, unchecked_bitmap{}, data{}, image{};
    std::u16string text;
};

struct Info {
    Word size{}, mask{}, type{}, state{}, id{}, pad{};
    Va submenu{}, checked_bitmap{}, unchecked_bitmap{}, data{}, text{};
    Word length{}, tail{};
    Va image{};
};
struct Accelerator {
    std::uint8_t flags, pad;
    Short key, command;
    bool operator==(const Accelerator&) const = default;
};
struct Table {
    std::vector<Accelerator> entries;
    Va resource{};
    unsigned references{1};
};
static_assert(sizeof(Info) == 80 && sizeof(Accelerator) == 6);

// MENUINFO fields. Only the guest observes them; nothing is drawn natively.
struct Details {
    Word style{}, max_height{}, help{};
    Va background{}, data{};
};
struct MenuInfo {
    Word size{}, mask{}, style{}, max_height{};
    Va background{};
    Word help{}, pad{};
    Va data{};
};
static_assert(sizeof(MenuInfo) == 40);

struct Menu {
    Va parent{};
    std::vector<Item> items;
    Details details{};
};
constexpr Word default_state = 0x1000;
struct Location { Va menu{}; std::size_t index{}; };
struct Invalid { Word code; };

struct Reader {
    const Memory& memory;
    Va cursor, end;
    bool extended{};
    std::vector<Va> created{}; // menus parsed so far, erased if parsing fails

    template<class T> T get() {
        if (cursor > end || end - cursor < sizeof(T)) throw Invalid{13};
        auto value = memory.read<T>(cursor);
        cursor += sizeof(T);
        return value;
    }
    std::u16string title() {
        std::u16string result;
        while (auto ch = get<char16_t>()) {
            if (result.size() == 65535) throw Invalid{13};
            result.push_back(ch);
        }
        return result;
    }
    void align() { cursor = (cursor + 3) & ~Va{3}; }
};

Word copy_text(Call& c, Va target, Word capacity, const std::u16string& text) {
    if (!target || !capacity) return Word(text.size());
    auto copy = text.substr(0, capacity - 1);
    c.memory.write(target, copy.c_str(), (copy.size() + 1) * 2);
    return Word(copy.size());
}

Item legacy(Call& c, Word flags, Va id, Va text, bool ansi) {
    Item result;
    result.type = flags & type_bits;
    result.state = flags & state_bits;
    if (flags & popup) result.submenu = id;
    else result.id = Word(id);
    if (flags & bitmap) result.image = text;
    else if (flags & owner_draw) result.data = text;
    else if (!(flags & separator) && text) result.text = ansi ? acp::decode(c.narrow(text)) : c.wide(text);
    return result;
}

Info info(Call& c, Va address) {
    auto size = c.memory.read<Word>(address);
    if (size != 72 && size != sizeof(Info)) throw Invalid{87};
    Info result;
    c.memory.read(address, &result, size);
    return result;
}

std::u16string guest_text(Call& c, Va text, bool ansi) {
    return ansi ? acp::decode(c.narrow(text)) : c.wide(text);
}

Word copy_narrow(Call& c, Va target, Word capacity, const std::u16string& text) {
    auto bytes = utf8(text);
    if (!target || !capacity) return Word(bytes.size());
    if (bytes.size() >= capacity) bytes.resize(capacity - 1);
    c.memory.write(target, bytes.c_str(), bytes.size() + 1);
    return Word(bytes.size());
}

void apply(Call& c, Item& item, const Info& data, bool ansi = false) {
    if (data.mask & 1) item.state = data.state;
    if (data.mask & 2) item.id = data.id;
    if (data.mask & 4) item.submenu = data.submenu;
    if (data.mask & 8) {
        item.checked_bitmap = data.checked_bitmap;
        item.unchecked_bitmap = data.unchecked_bitmap;
    }
    if (data.mask & 0x110) item.type = data.type;
    if (data.mask & 0x20) item.data = data.data;
    if (data.mask & 0x80) item.image = data.image;
    if ((data.mask & 0x10) && (item.type & bitmap)) item.image = data.text;
    else if ((data.mask & 0x10) && (item.type & owner_draw)) item.data = data.text;
    else if (data.mask & 0x50) item.text = data.text ? guest_text(c, data.text, ansi) : std::u16string{};
}

void query(Call& c, const Item& item, Va address, bool ansi = false) {
    auto data = info(c, address);
    if (data.mask & 1) data.state = item.state;
    if (data.mask & 2) data.id = item.id;
    if (data.mask & 4) data.submenu = item.submenu;
    if (data.mask & 8) {
        data.checked_bitmap = item.checked_bitmap;
        data.unchecked_bitmap = item.unchecked_bitmap;
    }
    if (data.mask & 0x110) data.type = item.type;
    if (data.mask & 0x20) data.data = item.data;
    if (data.mask & 0x80) data.image = item.image;
    if ((data.mask & 0x10) && (item.type & (bitmap | owner_draw))) {
        data.text = item.type & bitmap ? item.image : item.data;
        data.length = 0;
    } else if (data.mask & 0x50)
        data.length = ansi ? copy_narrow(c, data.text, data.length, item.text)
                           : copy_text(c, data.text, data.length, item.text);
    c.memory.write(address, &data, data.size);
}

} // namespace

struct Menus::Impl {
    ResourceApi* resources;
    handles::Table& table;
    handles::Map<Menu> menus{table};
    handles::Map<Table> keys{table};

    Impl(ResourceApi* api, handles::Table& handles) : resources(api), table(handles) {}

    Va issue() { return table.issue(handles::Kind::user); }

    Va create(Va parent = 0) {
        auto handle = issue();
        menus.emplace(handle, Menu{parent, {}, {}});
        return handle;
    }

    void erase(Va handle) {
        auto found = menus.find(handle);
        if (found == menus.end()) return;
        auto& menu = found->second;
        if (menu.parent) {
            auto& owner = menus.at(menu.parent).items;
            std::erase_if(owner, [&](const auto& item) { return item.submenu == handle; });
        }
        for (const auto& child : menu.items) if (child.submenu) {
            menus.at(child.submenu).parent = 0;
            erase(child.submenu);
        }
        menus.erase(found);
    }

    Location locate(Va handle, Word which, bool position, unsigned depth = 0) {
        if (depth >= max_depth) throw Invalid{87};
        const auto& items = menus.at(handle).items;
        if (position) return which < items.size() ? Location{handle, which} : Location{};
        for (unsigned i = 0; i < items.size(); ++i) {
            if (items[i].id == which) return {handle, i};
            if (items[i].submenu) {
                auto where = locate(items[i].submenu, which, false, depth + 1);
                if (where.menu) return where;
            }
        }
        return {};
    }

    void check_depth(Va handle, unsigned depth) const {
        if (depth >= max_depth) throw Invalid{87};
        for (const auto& item : menus.at(handle).items)
            if (item.submenu) check_depth(item.submenu, depth + 1);
    }

    void update(Location where, Item value, bool insert) {
        auto& items = menus.at(where.menu).items;
        auto old = insert ? 0 : items[where.index].submenu;
        if (value.submenu && value.submenu != old) {
            if (!menus.contains(value.submenu) || menus.at(value.submenu).parent) throw Invalid{1401};
            unsigned depth = 0;
            for (Va p = where.menu; p; p = menus.at(p).parent)
                if (p == value.submenu || ++depth >= max_depth) throw Invalid{87};
            check_depth(value.submenu, depth);
        }
        const auto child = value.submenu;
        if (insert) items.insert(items.begin() + where.index, std::move(value));
        else items[where.index] = std::move(value);
        if (old && old != child) menus.at(old).parent = 0;
        if (child) menus.at(child).parent = where.menu;
    }

    Va parse_menu(Reader& reader, Va parent, unsigned depth) {
        if (depth >= max_depth) throw Invalid{13};
        auto handle = create(parent);
        reader.created.push_back(handle);
        auto& items = menus.at(handle).items;
        for (;;) {
            Item entry;
            bool child, last;
            if (reader.extended) {
                reader.align();
                entry.type = reader.get<Word>();
                entry.state = reader.get<Word>();
                entry.id = reader.get<Word>();
                auto flags = reader.get<Short>();
                child = flags & 1;
                last = flags & 0x80;
            } else {
                auto flags = reader.get<Short>();
                child = flags & popup;
                last = flags & 0x80;
                entry.type = flags & type_bits;
                entry.state = flags & (state_bits & ~0x80u);
                if (!child) entry.id = reader.get<Short>();
            }
            entry.text = reader.title();
            if (child) {
                if (reader.extended) { reader.align(); reader.get<Word>(); } // context help ID
                entry.submenu = parse_menu(reader, handle, depth + 1);
            } else if (!entry.id && entry.text.empty()) entry.type |= separator;
            if (items.size() >= 65535) throw Invalid{13};
            items.push_back(std::move(entry));
            if (last) return handle;
        }
    }

    Va parse(Call& c, Va address, Va length) {
        if (!address || length > max_template || address >= (Va{1} << 47) || !length) throw Invalid{13};
        Reader reader{c.memory, address, address + length};
        try {
            auto version = reader.get<Short>();
            auto skip = reader.get<Short>();
            if (version > 1 || (version && skip < 4)) throw Invalid{13};
            reader.extended = version == 1;
            reader.cursor += skip;
            return parse_menu(reader, 0, 0);
        } catch (...) {
            // A partial tree is never published, even when a nested title
            // crosses the end of the resource or a protected guest page.
            for (auto handle : reader.created) menus.erase(handle);
            throw;
        }
    }

    struct Resource { Va address, length; };
    Resource resource(Call& c,Va module,Va name,Word type,bool ansi) {
        if (!resources) throw Invalid{1812};
        auto api = [&](std::string_view operation, std::initializer_list<Va> args) {
            Call request(c.memory, args);
            auto value = resources->dispatch(operation, request).value();
            if (!value) throw Invalid{request.error() ? request.error() : 1812};
            return value;
        };
        auto info = api(ansi ? "FindResourceA" : "FindResourceW", {module, name, type});
        auto length = api("SizeofResource", {module, info});
        auto data = api("LoadResource", {module, info});
        return {api("LockResource", {data}), length};
    }

    Va load(Call& c, Va module, Va name, bool ansi = false) {
        auto [address,length] = resource(c,module,name,4,ansi);
        return parse(c,address,length);
    }

    Va accelerators(Call& c,Va module,Va name,bool ansi) {
        // RT_ACCELERATOR has no header. The last 8-byte resource entry
        // carries bit 7, which is not part of a 6-byte application ACCEL.
        struct Entry { Short flags,key,command,padding; };
        static_assert(sizeof(Entry)==8);
        auto [address,length] = resource(c,module,name,9,ansi);
        if (!length || length%sizeof(Entry) || length/sizeof(Entry)>32767) throw Invalid{13};
        Table table;
        table.resource=address;
        table.entries.reserve(length/sizeof(Entry));
        for (Va offset=0;offset<length;offset+=sizeof(Entry)) {
            auto entry=c.memory.read<Entry>(address+offset);
            if ((entry.flags&~0x9fu) || bool(entry.flags&0x80)!=(offset+sizeof(Entry)==length))
                throw Invalid{13};
            table.entries.push_back({std::uint8_t(entry.flags&0x1f),0,entry.key,entry.command});
        }
        // An unloaded module's address may be reused. Compare the table
        // contents before sharing a previous handle at the same address.
        for (auto& [handle,loaded] : keys) {
            if (loaded.resource==address && loaded.entries==table.entries) {
                if (loaded.references==~0u) throw Invalid{8};
                ++loaded.references;
                return handle;
            }
        }
        auto handle=issue();
        keys.emplace(handle,std::move(table));
        return handle;
    }

    Va change(Call& c, std::string_view name, Va handle) {
        const auto which = Word(c.arg(1));
        const auto flags = Word(c.arg(2));
        const bool ansi = name.ends_with('A');
        bool extended = name.starts_with("InsertMenuItem") || name.starts_with("SetMenuItemInfo");
        bool position = extended ? flags != 0 : (flags & by_position) != 0;
        bool insert = name.starts_with("InsertMenu");
        auto where = locate(handle, which, position);
        auto count = menus.at(handle).items.size();
        if (!where.menu && insert && position && which >= count) where = {handle, count};
        if (!where.menu) throw Invalid{1456};
        Item value;
        if (extended) {
            if (!insert) value = menus.at(where.menu).items[where.index];
            apply(c, value, info(c, c.arg(3)), ansi);
        } else value = legacy(c, flags, c.arg(3), c.arg(4), ansi);
        update(where, std::move(value), insert);
        return 1;
    }

    Va default_item(Va handle, bool position, Word flags, unsigned depth) {
        if (depth >= max_depth) return missing;
        const auto& items = menus.at(handle).items;
        for (unsigned i = 0; i < items.size(); ++i) {
            const auto& item = items[i];
            if (!(item.state & default_state)) continue;
            if ((item.state & disabled) && !(flags & 1)) return missing; // GMDI_USEDISABLED
            if (item.submenu && (flags & 2)) { // GMDI_GOINTOPOPUPS
                auto inner = default_item(item.submenu, position, flags, depth + 1);
                if (inner != missing) return inner;
            }
            return position ? i : (item.submenu ? missing : item.id);
        }
        return missing;
    }

    Va invoke(std::string_view name, Call& c) {
        if (name == "CreateMenu" || name == "CreatePopupMenu") return create();
        auto handle = c.arg(0);
        if (name == "LoadMenuW" || name == "LoadMenuA") return load(c, handle, c.arg(1), name.ends_with('A'));
        if (name == "LoadMenuIndirectW" || name == "LoadMenuIndirectA") return parse(c, handle, max_template);
        if (name == "IsMenu") {
            if (!menus.contains(handle)) { c.error(1401); return 0; }
            return 1;
        }
        if (name == "LoadAcceleratorsW" || name == "LoadAcceleratorsA")
            return accelerators(c,handle,c.arg(1),name.ends_with('A'));
        if (name == "CreateAcceleratorTableW" || name == "CreateAcceleratorTableA") {
            auto count = Word(c.arg(1));
            if (!count || count > 32767) throw Invalid{87};
            std::vector<Accelerator> entries(count);
            c.memory.read(handle, entries.data(), entries.size() * sizeof(Accelerator));
            auto result = issue();
            for (auto& entry : entries) { entry.flags&=0x1f; entry.pad=0; }
            keys.emplace(result, Table{std::move(entries)});
            return result;
        }
        if (name == "DestroyAcceleratorTable" || name == "CopyAcceleratorTableW" ||
            name == "CopyAcceleratorTableA") {
            auto it=keys.find(handle);
            if (it==keys.end()) throw Invalid{1403};
            auto& table=it->second;
            if (name=="DestroyAcceleratorTable") {
                if (--table.references) return 0;
                keys.erase(it);
                return 1;
            }
            if (!c.arg(1)) return table.entries.size();
            int requested=int(c.arg(2));
            if (requested<0) throw Invalid{87};
            auto n=std::min(table.entries.size(),std::size_t(requested));
            if (n) c.memory.write(c.arg(1),table.entries.data(),n*sizeof(Accelerator));
            return n;
        }
        if (!menus.contains(handle)) throw Invalid{1401};
        if (name == "DestroyMenu") { erase(handle); return 1; }
        auto& items = menus.at(handle).items;
        if (name == "GetMenuItemCount") return items.size();
        if (name == "AppendMenuW" || name == "AppendMenuA") {
            auto value = legacy(c, Word(c.arg(1)), c.arg(2), c.arg(3), name.ends_with('A'));
            update({handle, items.size()}, std::move(value), true);
            return 1;
        }
        if (name.starts_with("InsertMenu") || name.starts_with("ModifyMenu") ||
            name.starts_with("SetMenuItemInfo")) return change(c, name, handle);
        if (name == "SetMenuInfo" || name == "GetMenuInfo") {
            if (!c.arg(1)) throw Invalid{87};
            auto data = c.memory.read<MenuInfo>(c.arg(1));
            if (data.size != sizeof(MenuInfo)) throw Invalid{87};
            if (name == "GetMenuInfo") {
                const auto& d = menus.at(handle).details;
                if (data.mask & 1) data.max_height = d.max_height;
                if (data.mask & 2) data.background = d.background;
                if (data.mask & 4) data.help = d.help;
                if (data.mask & 8) data.data = d.data;
                if (data.mask & 0x10) data.style = d.style;
                c.memory.write(c.arg(1), data);
                return 1;
            }
            if (data.mask & ~0x8000001fu) throw Invalid{87};
            auto store = [&](auto& self, Va id, unsigned depth) -> void {
                if (depth >= max_depth) throw Invalid{87};
                auto& d = menus.at(id).details;
                if (data.mask & 1) d.max_height = data.max_height;
                if (data.mask & 2) d.background = data.background;
                if (data.mask & 4) d.help = data.help;
                if (data.mask & 8) d.data = data.data;
                if (data.mask & 0x10) d.style = data.style;
                if (data.mask & 0x80000000u)
                    for (const auto& item : menus.at(id).items)
                        if (item.submenu) self(self, item.submenu, depth + 1);
            };
            store(store, handle, 0);
            return 1;
        }
        if (name == "GetMenuContextHelpId") return menus.at(handle).details.help;
        if (name == "SetMenuContextHelpId") {
            menus.at(handle).details.help = Word(c.arg(1));
            return 1;
        }
        if (name == "SetMenuDefaultItem") {
            // Exactly one item of the menu can carry MFS_DEFAULT; -1 clears it.
            const auto which = Word(c.arg(1));
            if (which == missing) {
                for (auto& item : items) item.state &= ~default_state;
                return 1;
            }
            auto where = locate(handle, which, c.arg(2) != 0);
            if (!where.menu || where.menu != handle) throw Invalid{1456};
            for (auto& item : items) item.state &= ~default_state;
            items[where.index].state |= default_state;
            return 1;
        }
        if (name == "GetMenuDefaultItem") return default_item(handle, c.arg(1) != 0, Word(c.arg(2)), 0);

        auto which = Word(c.arg(1));
        if (name == "GetMenuItemID") {
            if (which >= items.size() || items[which].submenu) return missing;
            return items[which].id;
        }
        if (name == "GetSubMenu") return which < items.size() ? items[which].submenu : 0;
        if (name == "CheckMenuRadioItem") {
            auto end = Word(c.arg(2)), target = Word(c.arg(3));
            bool position = c.arg(4) & by_position, set = false;
            for (unsigned i = 0; i < items.size(); ++i) {
                auto& item = items[i];
                auto key = position ? i : item.id;
                if (key < which || key > end || (item.type & separator)) continue;
                if (key == target) { item.state |= checked; item.type |= 0x200; set = true; }
                else item.state &= ~checked;
            }
            return set;
        }
        Word flags = Word(c.arg(name.starts_with("GetMenuString") ? 4 : 2));
        bool position = name.starts_with("GetMenuItemInfo") ? flags != 0 : (flags & by_position) != 0;
        auto where = locate(handle, which, position);
        if (!where.menu) throw Invalid{1456};
        auto& owner = menus.at(where.menu).items;
        auto& item = owner[where.index];
        if (name.starts_with("GetMenuItemInfo")) {
            query(c, item, c.arg(3), name.ends_with('A'));
            return 1;
        }
        if (name == "GetMenuStringW") return copy_text(c, c.arg(2), Word(c.arg(3)), item.text);
        if (name == "GetMenuStringA") return copy_narrow(c, c.arg(2), Word(c.arg(3)), item.text);
        if (name == "GetMenuState") {
            auto state = item.type | item.state;
            if (!item.submenu) return state;
            return ((state | popup) & 0xff) | ((menus.at(item.submenu).items.size() & 0xff) << 8);
        }
        if (name == "CheckMenuItem" || name == "EnableMenuItem") {
            auto mask = name == "CheckMenuItem" ? checked : disabled;
            auto was = item.state & mask;
            item.state = (item.state & ~mask) | (flags & mask);
            return was;
        }
        if (name == "SetMenuItemBitmaps") {
            item.unchecked_bitmap = c.arg(3);
            item.checked_bitmap = c.arg(4);
            return 1;
        }
        if (name == "DeleteMenu" || name == "RemoveMenu") {
            auto sub = item.submenu;
            owner.erase(owner.begin() + where.index);
            if (sub) {
                menus.at(sub).parent = 0;
                if (name == "DeleteMenu") erase(sub);
            }
            return 1;
        }
        throw std::logic_error("unrecognized menu operation");
    }
};

Menus::Menus(ResourceApi* api, handles::Table& handles) : resources_(api), table_(handles) {}
Menus::~Menus() = default;

Menus::Impl& Menus::ensure_impl() {
    if (!impl_) impl_ = std::make_unique<Impl>(resources_, table_);
    return *impl_;
}

bool Menus::contains(Va menu) const { return impl_ && impl_->menus.contains(menu); }

bool Menus::destroy(Va menu) {
    if (!contains(menu)) return false;
    impl_->erase(menu);
    return true;
}

std::optional<unsigned> Menus::command(Va handle,unsigned message,Va key,unsigned modifiers) const {
    if (!impl_) return {};
    auto table=impl_->keys.find(handle);
    if (table==impl_->keys.end()) return {};
    bool vk=message==0x100 || message==0x104;
    if (!vk && message!=0x102 && message!=0x106) return {};
    // The Shift/Ctrl translation is already reflected in a character code.
    unsigned mask=vk ? 0x1c : 0x10;
    for (auto& k : table->second.entries)
        if (k.key==key && vk==bool(k.flags&1) && ((k.flags^modifiers)&mask)==0)
            return k.command;
    return {};
}

std::optional<Menus::Action> Menus::action(Va menu,unsigned id) const {
    if (!contains(menu)) return {};
    auto where=impl_->locate(menu,id,false);
    if (!where.menu) return {};
    auto& container=impl_->menus.at(where.menu);
    bool enabled=!(container.items[where.index].state&disabled);
    if (!container.parent) return Action{0,0,enabled};
    auto& siblings=impl_->menus.at(container.parent).items;
    auto item=std::ranges::find(siblings,where.menu,&Item::submenu);
    if (item==siblings.end()) return {};
    return Action{where.menu,unsigned(item-siblings.begin()),enabled && !(item->state&disabled)};
}

std::optional<Menus::Selection> Menus::select(Va menu, unsigned id) const {
    if (!contains(menu)) return {};
    try {
        auto where = impl_->locate(menu, id, false);
        if (!where.menu) return {};
        const auto& container = impl_->menus.at(where.menu);
        const auto& item = container.items[where.index];
        bool enabled = !(item.state & disabled) && !(item.type & separator) && !item.submenu;
        // A disabled ancestor popup also blocks selection.
        for (Va child = where.menu, parent = container.parent; parent && child != menu;
             child = parent, parent = impl_->menus.at(parent).parent) {
            auto& siblings = impl_->menus.at(parent).items;
            auto owner = std::ranges::find(siblings, child, &Item::submenu);
            if (owner == siblings.end() || (owner->state & disabled)) enabled = false;
        }
        return Selection{where.menu, unsigned(where.index), enabled, container.details.style};
    } catch (const Invalid&) { return {}; }
}

unsigned Menus::style(Va menu) const {
    if (!impl_) return 0;
    auto it = impl_->menus.find(menu);
    return it == impl_->menus.end() ? 0 : it->second.details.style;
}

std::vector<std::pair<unsigned,std::u16string>> Menus::commands(Va menu) const {
    std::vector<std::pair<unsigned,std::u16string>> found;
    if (!impl_) return found;
    auto visit = [&](auto&& self, Va id) -> void {
        const auto it = impl_->menus.find(id);
        if (it == impl_->menus.end()) return;
        for (const auto& item : it->second.items) {
            if (item.submenu) self(self,item.submenu);
            else if (!(item.type & separator)) found.emplace_back(item.id,item.text);
        }
    };
    visit(visit,menu);
    return found;
}

Va Menus::system_menu(Call& c,unsigned style) {
    try {
        auto& impl = ensure_impl();
        auto id=impl.create();
        auto& menu=impl.menus.at(id);
        auto add=[&](Word command,const char16_t* name,bool enabled=true) {
            Item entry;
            entry.id=command;
            entry.text=name;
            entry.state=enabled ? 0 : disabled;
            menu.items.push_back(std::move(entry));
        };
        add(0xf120,u"Restore",style&0x21000000);
        add(0xf010,u"Move",!(style&0x01000000));
        add(0xf000,u"Size",(style&0x40000) && !(style&0x21000000));
        add(0xf020,u"Minimize",(style&0x20000) && !(style&0x20000000));
        add(0xf030,u"Maximize",(style&0x10000) && !(style&0x01000000));
        menu.items.emplace_back().type=separator;
        add(0xf060,u"Close");
        return id;
    } catch (const Invalid& e) { c.error(e.code); return 0; }
}

Va Menus::load(Call& c, Va module, Va name) {
    try { return ensure_impl().load(c, module, name); }
    catch (const Invalid& e) { c.error(e.code); return 0; }
    catch (const MemoryFault&) { c.error(998); return 0; }
}

bool Menus::supports(std::string_view name) {
    constexpr std::string_view names[]{
        "CreateMenu", "CreatePopupMenu", "DestroyMenu", "IsMenu", "LoadMenuW", "LoadMenuIndirectW", "LoadMenuIndirectA",
        "AppendMenuW", "AppendMenuA", "InsertMenuW", "ModifyMenuW", "DeleteMenu", "RemoveMenu",
        "GetMenuItemCount", "GetMenuItemID", "GetSubMenu", "GetMenuStringW", "GetMenuState",
        "InsertMenuItemW", "SetMenuItemInfoW", "GetMenuItemInfoW", "SetMenuItemBitmaps",
        "CheckMenuItem", "CheckMenuRadioItem", "EnableMenuItem",
        "CreateAcceleratorTableW", "CreateAcceleratorTableA", "DestroyAcceleratorTable",
        "LoadAcceleratorsW", "LoadAcceleratorsA", "CopyAcceleratorTableW", "CopyAcceleratorTableA",
        "LoadMenuA", "InsertMenuA", "ModifyMenuA", "InsertMenuItemA", "SetMenuItemInfoA", "GetMenuItemInfoA",
        "GetMenuStringA", "SetMenuInfo", "GetMenuInfo", "SetMenuDefaultItem", "GetMenuDefaultItem",
        "GetMenuContextHelpId", "SetMenuContextHelpId"
    };
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> Menus::dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    try {
        return ensure_impl().invoke(name, c);
    } catch (const Invalid& e) {
        c.error(e.code);
    } catch (const MemoryFault&) {
        c.error(998);
    } catch (const FileError& e) {
        c.error(e.code);
    }
    if (name == "GetMenuItemCount" || name == "GetMenuItemID" || name == "GetMenuState" ||
        name == "CheckMenuItem" || name == "EnableMenuItem" || name == "GetMenuDefaultItem") return missing;
    return 0;
}

} // namespace transmute::win64
