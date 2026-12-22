#pragma once

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64::window_classes {
using Word = std::uint32_t;
using Text = std::u16string;
using View = std::u16string_view;

inline constexpr Word global_class = 0x4000;

struct Standard { Word atom; View name; Word controls{}; };
inline constexpr Standard standard_classes[]{
    {0x80,u"Button"}, {0x81,u"Edit"}, {0x82,u"Static"}, {0x83,u"ListBox"},
    {0x84,u"ScrollBar"}, {0x85,u"ComboBox"}, {0x8002,u"#32770"},
    {0x90,u"msctls_statusbar32",4}, {0x91,u"ToolbarWindow32",4},
    {0x92,u"SysTabControl32",8}, {0x93,u"tooltips_class32"},
    {0x94,u"SysListView32",1}, {0x95,u"SysHeader32",1},
    {0x96,u"ReBarWindow32",0x400}, {0x97,u"ComboBoxEx32",0x200},
    {0x98,u"SysTreeView32",2}, {0x99,u"msctls_progress32",0x20},
    {0x9a,u"MDIClient"}, {0x9b,u"msctls_updown32",0x10},
    // RichEdit classes appear once riched20/msftedit/riched32 load.
    {0x9c,u"RichEdit20W",0x10000}, {0x9d,u"RichEdit20A",0x10000},
    {0x9e,u"RICHEDIT50W",0x20000}, {0x9f,u"RichEdit",0x40000}
};

// The window procedures of the built-in classes. Each class has one per
// encoding, and both are addresses that guest code can call directly, as a
// superclass does with the lpfnWndProc GetClassInfo gave it. The runtime
// binds them to service slots; a call arrives in Gui::dispatch by name.
class Procedures {
public:
    struct Entry { Word atom; bool ansi; };
    static constexpr std::string_view suffix = ".WindowProc"; // then W or A

    Procedures() {
        // Without a guest program (native tests) nothing can call them.
        Va address = 0xffff0000;
        bind([&](View, std::string_view) { return address += 16; });
    }
    void bind(const std::function<Va(View, std::string_view)>& allocate) {
        entries_.clear();
        for (const auto& item : standard_classes)
            for (const bool ansi : {false, true})
                entries_.emplace(allocate(item.name, ansi ? "A" : "W"), Entry{item.atom, ansi});
    }
    const Entry* find(Va address) const {
        auto at = entries_.find(address);
        return at == entries_.end() ? nullptr : &at->second;
    }
    Va address(Word atom, bool ansi) const {
        for (const auto& [address, entry] : entries_)
            if (entry.atom == atom && entry.ansi == ansi) return address;
        throw std::logic_error("window class without a procedure");
    }
    // GetClassInfoA and GetWindowLongPtrA report the ANSI procedure of a
    // built-in class. Any other address is returned unchanged.
    Va encoded(Va procedure, bool ansi) const {
        auto* entry = find(procedure);
        return entry && entry->ansi != ansi ? address(entry->atom, ansi) : procedure;
    }

private:
    std::map<Va, Entry> entries_;
};

// The only differences between Win64 WNDCLASS and WNDCLASSEX are the first
// eight bytes (style + padding versus size + style) and the trailing icon.
struct Data {
    Word bytes{}, style{};
    Va proc{};
    int class_extra{}, window_extra{};
    Va instance{}, icon{}, cursor{}, background{}, menu{}, name{}, small_icon{};
};
static_assert(sizeof(Data)==80 && offsetof(Data,small_icon)==72);

struct Invalid { Word code; };

inline Text text(Call& c, Va address, bool wide, unsigned limit) {
    Text result;
    std::string bytes;
    for (unsigned i=0;i<=limit;++i) {
        auto ch=wide ? Word(c.memory.read<char16_t>(address+2*i)) :
                       Word(c.memory.read<std::uint8_t>(address+i));
        if (!ch) {
            if (!wide) return utf16(bytes);
            (void)utf8(result);
            return result;
        }
        if (wide) result.push_back(char16_t(ch));
        else bytes.push_back(char(ch));
    }
    throw Invalid{87};
}

struct Key {
    Va atom{};
    Text name;
    Key(Call& c, Va address, bool wide) {
        if (address<=0xffff) atom=address;
        else name=fold_case(text(c,address,wide,256));
    }
};

struct Labels { Va wide{}, ansi{}; };
struct Entry {
    Word atom{};
    Text name, key;
    Data data;
    bool system{}, global{}, unicode{true};
    std::vector<std::uint8_t> extra;
    std::vector<std::pair<Va,Va>> blocks;
    Labels names, menus;

    bool matches(const Key& id) const { return id.atom ? id.atom==atom : key==id.name; }

    // Keep both encodings in read-only guest memory. A temporary registration
    // buffer, or the stack frame used to request the data, can disappear.
    Labels store(Memory& memory, View label) {
        auto ansi=utf8(label);
        const auto offset=2*(label.size()+1);
        const auto bytes=(offset+ansi.size()+1+page_size-1)&~(page_size-1);
        constexpr Va begin=0x60001000000, end=0x60021000000;
        for (Va p=begin;p<=end-bytes;) {
            auto region=memory.region(p);
            if (region.allocation_base || region.end-p<bytes) { p=region.end; continue; }
            memory.map(p,bytes,Read|Write);
            try {
                memory.write(p,label.data(),2*label.size());
                memory.write(p+offset,ansi.c_str(),ansi.size()+1);
                memory.protect(p,bytes,Read);
                blocks.emplace_back(p,bytes);
            } catch (...) {
                memory.unmap(p,bytes);
                throw;
            }
            return {p,p+offset};
        }
        throw Invalid{8};
    }

    void menu(Call& c,Va value,bool wide) {
        menus=value<=0xffff ? Labels{value,value} : store(c.memory,text(c,value,wide,32767));
        data.menu=menus.wide;
    }

    void release(Memory& memory) {
        for (auto [base,length] : blocks) memory.unmap(base,length);
        blocks.clear();
    }

    Data record(Memory& memory,bool wide) {
        if (!names.wide) names=store(memory,name);
        auto result=data;
        result.bytes=sizeof(Data);
        result.name=wide ? names.wide : names.ansi;
        result.menu=wide ? menus.wide : menus.ansi;
        return result;
    }
};

using Ref = std::shared_ptr<Entry>;

// A reference is acquired before the first window creation callback, and
// held through WM_NCDESTROY. The class defaults are snapshotted separately:
// changing GCLP_WNDPROC changes future windows, not the current procedures.
struct Binding { Ref entry; Data data; };

class Registry {
    std::mutex mutex_;
    std::vector<Ref> entries_;
    Word next_atom_{0xc000};

    Ref find(const Key& key, Va instance, Word controls) {
        Ref fallback, process;
        for (const auto& entry : entries_) {
            if (!entry->matches(key)) continue;
            if (entry->system) { if (!fallback) fallback=entry; }
            else if (entry->global) fallback=entry;
            else if (entry->data.instance==instance) return entry;
            else if (!process) process=entry;
        }
        // A NULL instance stands for the process image, so CreateWindowEx
        // with hInstance NULL finds a class the executable registered.
        if (!instance && process) return process;
        if (fallback) return fallback;

        for (const auto& item : standard_classes) {
            if (item.controls && !(controls&item.controls)) continue;
            if (key.atom ? item.atom!=key.atom : fold_case(item.name)!=key.name) continue;
            auto entry=std::make_shared<Entry>();
            entry->atom=item.atom;
            entry->name=item.name;
            entry->key=fold_case(item.name);
            entry->system=true;
            entry->data.proc=procedures.address(item.atom,false);
            entry->data.style=global_class;
            if (item.atom==0x8002) entry->data.window_extra=32;
            entries_.push_back(entry);
            return entry;
        }
        return {};
    }

    Va add(Call& c, bool wide, bool extended) {
        auto address=c.arg(0);
        if (!address || (extended && c.memory.read<Word>(address)!=sizeof(Data))) throw Invalid{87};
        Data data;
        c.memory.read(address,&data,extended ? sizeof(Data) : offsetof(Data,small_icon));
        if (!extended) data.style=data.bytes;
        if (!data.proc || data.name<=0xffff || data.window_extra<0 || data.window_extra>65536 ||
            data.class_extra<0 || data.class_extra>65536) throw Invalid{87};
        auto entry=std::make_shared<Entry>();
        entry->name=text(c,data.name,wide,256);
        if (entry->name.empty()) throw Invalid{87};
        entry->key=fold_case(entry->name);
        entry->global=(data.style&global_class)!=0;
        entry->unicode=wide;
        for (const auto& current : entries_) {
            if (current->system || current->key!=entry->key) continue;
            // A class atom identifies a name. The owning instance still
            // distinguishes independent local registrations of that name.
            if (current->data.instance==data.instance || (entry->global && current->global))
                throw Invalid{1410};
            entry->atom=current->atom;
        }
        if (!entry->atom && next_atom_>0xffff) throw Invalid{8};
        entry->data=data;
        entry->data.name=0;
        entry->extra.resize(data.class_extra);
        try {
            entry->menu(c,data.menu,wide);
            entries_.push_back(entry);
        } catch (...) { entry->release(c.memory); throw; }
        if (!entry->atom) entry->atom=next_atom_++;
        return entry->atom;
    }

    Va remove(Call& c, bool wide) {
        Key key(c,c.arg(0),wide);
        auto instance=c.arg(1);
        auto registered=[&](Va owner) {
            return std::ranges::find_if(entries_,[&](const Ref& entry) {
                return !entry->system && entry->data.instance==owner && entry->matches(key);
            });
        };
        auto at=registered(instance);
        // A class registered with a NULL instance belongs to the process image.
        if (at==entries_.end() && instance) at=registered(0);
        if (at==entries_.end()) throw Invalid{1411};
        if (at->use_count()>1) throw Invalid{1412};
        (*at)->release(c.memory);
        entries_.erase(at);
        return 1;
    }

    Va describe(Call& c, bool wide, bool extended, Word controls) {
        const auto output=c.arg(2);
        if (!output || (extended && c.memory.read<Word>(output)!=sizeof(Data))) throw Invalid{87};
        auto entry=find(Key(c,c.arg(1),wide),c.arg(0),controls);
        if (!entry) throw Invalid{1411};
        auto result=entry->record(c.memory,wide);
        result.proc=procedures.encoded(result.proc,!wide);
        if (!extended) { result.bytes=result.style; result.style=0; }
        c.memory.write(output,&result,extended ? sizeof(Data) : offsetof(Data,small_icon));
        return 1;
    }

    Va attribute(Call& c, std::string_view api, const Ref& entry) {
        if (!entry) throw Invalid{1400};
        auto& data=entry->data;
        const int index=int(c.arg(1));
        const auto bytes=api.ends_with("Word") ? 2u : api.find("Ptr")!=api.npos ? 8u : 4u;
        const bool set=api.starts_with("Set");
        auto narrow=[&](Va n) -> Va {
            return bytes==2 ? std::uint16_t(n) : bytes==4 ? Word(n) : n;
        };
        const auto value=set ? narrow(c.arg(2)) : 0;
        Va old{};
        auto field=[&](auto& member) {
            old=member;
            if (set) member=value;
        };
        if (index>=0) {
            if (std::size_t(index)+bytes>entry->extra.size()) throw Invalid{1413};
            std::memcpy(&old,entry->extra.data()+index,bytes);
            if (set) std::memcpy(entry->extra.data()+index,&value,bytes);
            return old;
        }
        if ((bytes==2 && index!=-32) || (set && index==-32)) throw Invalid{1413};
        if (set && (index==-20 || index==-18) && value>65536) throw Invalid{87};
        switch (index) {
        case -32: old=entry->atom; break;
        case -34: field(data.small_icon); break;
        case -26: field(data.style); break;
        case -24:
            if (set && !value) throw Invalid{87};
            field(data.proc);
            old=procedures.encoded(old,api.ends_with('A'));
            break;
        case -20: field(data.class_extra); break;
        case -18: field(data.window_extra); break;
        case -16: field(data.instance); break;
        case -14: field(data.icon); break;
        case -12: field(data.cursor); break;
        case -10: field(data.background); break;
        case -8:
            old=api.ends_with('W') ? entry->menus.wide : entry->menus.ansi;
            if (set) entry->menu(c,value,api.ends_with('W'));
            break;
        default: throw Invalid{1413};
        }
        return narrow(old);
    }

public:
    Procedures procedures;

    Va background(const Ref& entry) {
        std::lock_guard lock(mutex_);
        return entry ? entry->data.background : 0;
    }

    Binding bind(Call& c, Va key, Va instance, bool wide, Word controls) {
        std::lock_guard lock(mutex_);
        auto entry=find(Key(c,key,wide),instance,controls);
        if (!entry) throw Invalid{1407};
        return {entry,entry->data};
    }

    static bool supports(std::string_view api) {
        constexpr std::string_view names[]{
            "GetClassInfoW","GetClassInfoA","GetClassInfoExW","GetClassInfoExA",
            "RegisterClassW","RegisterClassA","RegisterClassExW","RegisterClassExA",
            "UnregisterClassW","UnregisterClassA","GetClassLongPtrW","GetClassLongPtrA",
            "SetClassLongPtrW","SetClassLongPtrA","GetClassLongW","GetClassLongA",
            "SetClassLongW","SetClassLongA","GetClassWord","SetClassWord","IsWindowUnicode"
        };
        return std::ranges::find(names,api)!=std::end(names);
    }

    Va dispatch(std::string_view api, Call& c, Word controls, const Ref& entry) {
        std::lock_guard lock(mutex_);
        const bool wide=api.ends_with('W'),extended=api.find("Ex")!=api.npos;
        try {
            if (api.starts_with("GetClassInfo")) return describe(c,wide,extended,controls);
            if (api.starts_with("RegisterClass")) return add(c,wide,extended);
            if (api.starts_with("UnregisterClass")) return remove(c,wide);
            if (api=="IsWindowUnicode") return entry && entry->unicode;
            return attribute(c,api,entry);
        } catch (const Invalid& e) { c.error(e.code); }
        catch (const MemoryFault&) { c.error(998); }
        catch (const FileError& e) { c.error(e.code); }
        return 0;
    }
};

} // namespace transmute::win64::window_classes
