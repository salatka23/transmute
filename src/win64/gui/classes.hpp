#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <atomic>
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

// CS_* bits and window bytes as GetClassInfo reports them.
struct Standard { Word atom; View name; Word controls{}, style{}, extra{}; };
inline constexpr Standard standard_classes[]{
    {0x80,u"Button",0,0x8b}, {0x81,u"Edit",0,0x88,8}, {0x82,u"Static",0,0x88}, {0x83,u"ListBox",0,0x88,8},
    {0x84,u"ScrollBar",0,0x8b}, {0x85,u"ComboBox",0,0x8b,8}, {0x86,u"ComboLBox",0,0x808,8}, {0x8002,u"#32770",0,0x808,30},
    {0x90,u"msctls_statusbar32",4}, {0x91,u"ToolbarWindow32",4},
    {0x92,u"SysTabControl32",8}, {0x93,u"tooltips_class32"},
    {0x94,u"SysListView32",1}, {0x95,u"SysHeader32",1},
    {0x96,u"ReBarWindow32",0x400}, {0x97,u"ComboBoxEx32",0x200},
    {0x98,u"SysTreeView32",2}, {0x99,u"msctls_progress32",0x20},
    {0x9a,u"MDIClient"}, {0x9b,u"msctls_updown32",0x10},
    {0xa0,u"msctls_trackbar32",4}, {0xa1,u"SysLink",0x8000}, {0xa2,u"msctls_hotkey32",0x40},
    {0xa3,u"SysAnimate32",0x80}, {0xa4,u"SysIPAddress32",0x800}, {0xa5,u"SysPager",0x1000},
    {0xa6,u"SysMonthCal32",0x100}, {0xa7,u"SysDateTimePick32",0x100},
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

    using Allocate = std::function<Va(View,std::string_view)>;
    void bind(Allocate allocate) { allocate_ = std::move(allocate); }
    const Entry* find(Va address) const {
        std::scoped_lock guard(lock_);
        const auto at = entries_.find(address);
        // Nodes are only added. A published entry never changes.
        return at == entries_.end() ? nullptr : &at->second;
    }
    Va address(Word atom, bool ansi) const {
        std::scoped_lock guard(lock_);
        for (const auto& [address, entry] : entries_)
            if (entry.atom == atom && entry.ansi == ansi) return address;
        for (const auto& item : standard_classes) {
            if (item.atom != atom) continue;
            // Native tests without a runtime use synthetic addresses.
            const Va address = allocate_ ? allocate_(item.name, ansi ? "A" : "W")
                                         : 0xffff0000 + 16 * (entries_.size() + 1);
            entries_.emplace(address,Entry{atom,ansi});
            return address;
        }
        throw std::logic_error("window class without a procedure");
    }
    // GetClassInfoA and GetWindowLongPtrA report the ANSI procedure of a
    // built-in class. Any other address is returned unchanged.
    Va encoded(Va procedure, bool ansi) const {
        auto* entry = find(procedure);
        return entry && entry->ansi != ansi ? address(entry->atom, ansi) : procedure;
    }

    // A program that asks for a window procedure of the other encoding gets
    // a handle instead of the address. Only CallWindowProc and SetWindowLongPtr
    // understand it: they convert the strings of messages.
    struct Target { Va proc{}; bool ansi{}; };
    Va shown(Va procedure, bool native_ansi, bool ansi) {
        auto* entry = find(procedure);
        if (native_ansi == ansi || !procedure || handle(procedure)) return procedure;
        if (entry && entry->atom != 0x81) return encoded(procedure, ansi); // both versions exist
        std::scoped_lock guard(lock_);
        for (std::size_t i = 0; i < targets_.size(); ++i)
            if (targets_[i].proc == procedure && targets_[i].ansi == native_ansi) return first_handle + i;
        if (targets_.size() > 0xefff) return procedure;
        targets_.push_back({procedure, native_ansi});
        return first_handle + targets_.size() - 1;
    }
    static bool handle(Va value) { return value >= first_handle && value <= 0xffffffff; }
    Target resolve(Va value, bool ansi) const {
        if (handle(value)) {
            std::scoped_lock guard(lock_);
            if (value - first_handle < targets_.size()) return targets_[std::size_t(value - first_handle)];
        }
        return {value, ansi};
    }

private:
    static constexpr Va first_handle = 0xffff1000;
    Allocate allocate_;
    mutable std::map<Va, Entry> entries_;
    mutable std::mutex lock_;
    std::vector<Target> targets_;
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
            if (!wide) return acp::decode(bytes);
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
    bool system{}, global{}, unicode{true}, removed{};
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
    std::vector<Ref> entries_; // the newest class last
    Word next_atom_{0xc000};
    Va main_{};

    // The loader aligns modules at 64 KB; the low bits do not matter.
    static bool same(Va a, Va b) { return (a>>16)==(b>>16); }
    Va owner(Call& c, Va instance) {
        if (instance) return instance;
        if (!main_) main_=c.image_base();
        return main_;
    }
    Va home(Word controls) const { return controls ? common_module : user_module; }

    // Classes of the module first, then global and built-in ones. With
    // `any`, a class of another module is the last choice.
    Ref find(const Key& key, Va instance, Word controls, bool any = false) {
        Ref fallback, process;
        for (auto at=entries_.rbegin(); at!=entries_.rend(); ++at) {
            const auto& entry=*at;
            if (!entry->matches(key)) continue;
            if (entry->system) { if (!fallback) fallback=entry; }
            else if (entry->global) fallback=entry;
            else if (instance && same(entry->data.instance,instance)) return entry;
            else if (!process) process=entry;
        }
        // A NULL instance finds the last class any module registered.
        if (any && !instance && process) return process;
        if (fallback) return fallback->removed ? Ref{} : fallback;

        for (const auto& item : standard_classes) {
            if (item.controls && !(controls&item.controls)) continue;
            if (key.atom ? item.atom!=key.atom : fold_case(item.name)!=key.name) continue;
            auto entry=std::make_shared<Entry>();
            entry->atom=item.atom;
            entry->name=item.name;
            entry->key=fold_case(item.name);
            entry->system=true;
            entry->data.proc=procedures.address(item.atom,false);
            entry->data.style=item.controls ? global_class : item.style;
            entry->data.window_extra=int(item.extra);
            entry->data.instance=home(item.controls);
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
        data.instance=owner(c,data.instance);
        if (user_module && same(data.instance,user_module)) throw Invalid{87};
        if (entry->global)
            for (const auto& item : standard_classes)
                if (!item.controls && fold_case(item.name)==entry->key) throw Invalid{1410};
        for (const auto& current : entries_) {
            if (current->system || current->key!=entry->key) continue;
            // A class atom identifies a name. The owning instance still
            // distinguishes independent local registrations of that name.
            if (same(current->data.instance,data.instance) || (entry->global && current->global))
                throw Invalid{1410};
            entry->atom=current->atom;
        }
        if (!entry->atom && next_atom_>0xffff) throw Invalid{8};
        const auto target=procedures.resolve(data.proc,!wide);
        data.proc=target.proc;
        entry->unicode=!target.ansi;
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

    Va remove(Call& c, bool wide, Word controls) {
        const auto entry=find(Key(c,c.arg(0),wide),owner(c,c.arg(1)),controls);
        if (!entry) throw Invalid{1411};
        if (entry.use_count()>2) throw Invalid{1412}; // the table, this function and a window
        if (entry->system) { entry->removed=true; return 1; }
        entry->release(c.memory);
        std::erase(entries_,entry);
        return 1;
    }

    Va describe(Call& c, bool wide, bool extended, Word controls) {
        const auto output=c.arg(2);
        if (!output) throw Invalid{998};
        const auto instance=c.arg(0) ? c.arg(0) : user_module.load();
        const auto entry=find(Key(c,c.arg(1),wide),instance,controls);
        if (!entry) throw Invalid{1411};
        auto result=entry->record(c.memory,wide);
        result.proc=entry->system ? procedures.encoded(result.proc,!wide) :
                                    procedures.shown(result.proc,!entry->unicode,!wide);
        if (entry->system || entry->global) result.instance=c.arg(0);
        if (user_module && same(result.instance,user_module)) result.instance=0;
        if (!extended) { result.bytes=result.style; result.style=0; }
        else result.bytes=c.memory.read<Word>(output); // the size is neither checked nor set
        c.memory.write(output,&result,extended ? sizeof(Data) : offsetof(Data,small_icon));
        return entry->atom;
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
            old=entry->system ? procedures.encoded(data.proc,api.ends_with('A')) :
                                procedures.shown(data.proc,!entry->unicode,api.ends_with('A'));
            if (set) {
                const auto target=procedures.resolve(value,api.ends_with('A'));
                data.proc=target.proc;
                entry->unicode=!target.ansi;
            }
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
    std::atomic<Va> user_module{}, common_module{}; // their base addresses once loaded

    std::pair<Va, Va> icons(const Ref& entry) { // large, small
        std::lock_guard lock(mutex_);
        return entry ? std::pair{entry->data.icon, entry->data.small_icon} : std::pair<Va, Va>{};
    }

    Va cursor(const Ref& entry) {
        std::lock_guard lock(mutex_);
        return entry ? entry->data.cursor : 0;
    }
    Word style(const Ref& entry) {
        std::lock_guard lock(mutex_);
        return entry ? entry->data.style : 0;
    }

    Va background(const Ref& entry) {
        std::lock_guard lock(mutex_);
        return entry ? entry->data.background : 0;
    }

    Binding bind(Call& c, Va key, Va instance, bool wide, Word controls) {
        std::lock_guard lock(mutex_);
        auto entry=find(Key(c,key,wide),instance,controls,true);
        if (!entry) throw Invalid{1407};
        return {entry,entry->data};
    }

    static bool supports(std::string_view api) {
        constexpr std::string_view names[]{
            "GetClassInfoW","GetClassInfoA","GetClassInfoExW","GetClassInfoExA",
            "RegisterClassW","RegisterClassA","RegisterClassExW","RegisterClassExA",
            "UnregisterClassW","UnregisterClassA","GetClassLongPtrW","GetClassLongPtrA",
            "SetClassLongPtrW","SetClassLongPtrA","GetClassLongW","GetClassLongA",
            "SetClassLongW","SetClassLongA","GetClassWord","SetClassWord"
        };
        return std::ranges::find(names,api)!=std::end(names);
    }

    Va dispatch(std::string_view api, Call& c, Word controls, const Ref& entry) {
        std::lock_guard lock(mutex_);
        const bool wide=api.ends_with('W'),extended=api.find("Ex")!=api.npos;
        try {
            if (api.starts_with("GetClassInfo")) return describe(c,wide,extended,controls);
            if (api.starts_with("RegisterClass")) return add(c,wide,extended);
            if (api.starts_with("UnregisterClass")) return remove(c,wide,controls);
            return attribute(c,api,entry);
        } catch (const Invalid& e) { c.error(e.code); }
        catch (const MemoryFault&) { c.error(998); }
        catch (const FileError& e) { c.error(e.code); }
        return 0;
    }
};

} // namespace transmute::win64::window_classes
