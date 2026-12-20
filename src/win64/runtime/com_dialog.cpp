#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/file_dialog.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/shell/paths.hpp"
#include "win64/runtime/shell/pidl.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <charconv>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
using Byte=std::uint8_t;
using Guid=std::array<Byte,16>;
using String=std::u16string;
using View=std::u16string_view;
using Paths=std::vector<String>;
using Lock=std::unique_lock<std::mutex>;
constexpr Guid id(Word a,unsigned b,unsigned c,Va tail) {
    Guid value{Byte(a),Byte(a>>8),Byte(a>>16),Byte(a>>24),Byte(b),Byte(b>>8),Byte(c),Byte(c>>8)};
    for (unsigned i=0;i<8;++i) value[8+i]=Byte(tail>>(56-8*i));
    return value;
}
constexpr Guid unknown=id(0,0,0,0xc000000000000046);
constexpr Guid open_class=id(0xdc1c5a9c,0xe88a,0x4dde,0xa5a160f82a20aef7);
constexpr Guid save_class=id(0xc0b4e2f3,0xba21,0x4773,0x8dba335ec946eb8b);
constexpr Guid modal=id(0xb4db1657,0x70d7,0x485e,0x8e3e6fcb5a5c1802);
constexpr Guid file_dialog=id(0x42f85136,0xdb7e,0x439c,0x85f1e4075d135fc8);
enum class Kind { Open, Save, Array, Cursor };
constexpr Guid interfaces[]{id(0xd57c7288,0xd4ad,0x4768,0xbe029d969532d960),
                            id(0x84bccd23,0x5fde,0x4cdb,0xaea4af64b83d78ab),
                            id(0xb63ea76d,0x1f85,0x456f,0xa19c48159efa858b),
                            id(0x70629033,0xe363,0x4a28,0xa5670db78006e6d7)};
constexpr unsigned counts[]{29,32,10,7};
constexpr Word invalid=0x80070057,bad_pointer=0x80004003,no_interface=0x80004002;
constexpr Word no_memory=0x8007000e,fail=0x80004005,not_implemented=0x80004001;
constexpr Word unexpected=0x8000ffff,cancelled=0x800704c7,no_connection=0x80040200;
constexpr Word pick_folders=0x20,force_filesystem=0x40,non_storage=0x80,multiple=0x200;
constexpr Word path_required=0x800,file_required=0x1000,no_readonly=0x8000;
constexpr std::string_view prefix="COM.Picker.";

Word error(Word code) { return code ? 0x80070000u|(code&0xffff) : fail; }

String text(Call& c,Va address) {
    if (!address) throw FileError(87,"null dialog string");
    try {
        auto result=c.wide(address,32768);
        (void)utf8(result);
        return result;
    } catch (const MemoryFault&) { throw; }
      catch (const FileError&) { throw; }
      catch (const std::runtime_error&) { throw FileError(206,"unterminated dialog string"); }
}

bool has_iid(Kind kind,const Guid& iid) {
    return iid==unknown || iid==interfaces[unsigned(kind)] ||
           ((kind==Kind::Open || kind==Kind::Save) && (iid==file_dialog || iid==modal));
}

struct Sink {
    Va address{};
    Word calls{};
    bool revoked{};
};

struct Picker {
    // https://learn.microsoft.com/windows/win32/shell/common-file-dialog
    explicit Picker(bool save) : save(save),options(save ? 0x880a : 0x1808),
                                 title(save ? u"Save As" : u"Open"),button(save ? u"Save" : u"Open") {}
    bool save{},showing{},accepting{};
    Word options{},index{1},next_cookie{1};
    String directory,default_directory,title,button,label,suggested,extension;
    std::vector<std::pair<String,String>> types;
    Paths places,selection,results;
    std::map<Word,std::shared_ptr<Sink>> sinks;
    std::optional<Word> closed;
};

struct Object {
    VirtualMemory& vm;
    Kind kind;
    Va self{};
    Word refs{1},position{};
    std::unique_ptr<Picker> picker;
    std::shared_ptr<const Paths> paths;
    Object(VirtualMemory& vm,Kind kind) : vm(vm),kind(kind) {}
    ~Object() { if (self) vm.release(self); }
};

struct Scratch {
    VirtualMemory& vm;
    Va address;
    ~Scratch() { if (address) vm.release(address); }
};

// Every guest call, including an event sink's AddRef and Release, can
// reenter the dialog. No object-table lock may span that transition.
template<class Action>
Word outside(Lock& lock,Action action) {
    lock.unlock();
    try {
        const auto result=Word(action());
        lock.lock();
        return result;
    } catch (...) {
        lock.lock();
        throw;
    }
}

Word invoke(Call& c,Lock& lock,Va target,unsigned slot,std::span<const Va> args) {
    const auto method=c.memory.read<Va>(c.memory.read<Va>(target)+8*slot);
    return method ? outside(lock,[&] { return c.callback(method,args); }) : not_implemented;
}
} // namespace

struct Com::Dialogs {
    Com& owner;
    Files& files;
    VirtualMemory& vm;
    std::mutex mutex;
    std::array<Va,32> slots{};
    std::map<Va,std::shared_ptr<Object>> objects;
    explicit Dialogs(Com& com) : owner(com),files(*com.files_),vm(com.vm_) {}

    Word publish(Memory& m,const std::shared_ptr<Object>& object,Va out) {
        if (!out) return bad_pointer;
        m.write<Va>(out,0);
        const auto bytes=8*counts[unsigned(object->kind)];
        const auto address=object->self=vm.allocate(8+bytes);
        if (!address) return no_memory;
        m.write(address,address+8);
        m.write(address+8,slots.data(),bytes);
        if (!objects.emplace(address,object).second) return no_memory;
        try { m.write(out,address); }
        catch (...) { objects.erase(address); throw; }
        return 0;
    }

    Word create(Call& c,Kind kind,const Guid& iid,Va out) {
        if (!has_iid(kind,iid)) return no_interface;
        auto object=std::make_shared<Object>(vm,kind);
        object->picker=std::make_unique<Picker>(kind==Kind::Save);
        std::lock_guard lock(mutex);
        return publish(c.memory,object,out);
    }

    Word collection(Memory& m,Kind kind,std::shared_ptr<const Paths> paths,Va out,Word position=0) {
        auto object=std::make_shared<Object>(vm,kind);
        object->paths=std::move(paths);
        object->position=position;
        return publish(m,object,out);
    }

    // Both shell constructors and picker results expose the same array
    // and enumerator ABI. Copy all path components before publishing it.
    Word from_items(Call& c,bool single) {
        const auto out=c.arg(2);
        if (!out) return bad_pointer;
        auto& m=c.memory;
        m.write<Va>(out,0);
        if (!c.arg(0) || !c.arg(1)) return bad_pointer;
        auto paths=std::make_shared<Paths>();
        if (single) {
            if (!has_iid(Kind::Array,m.read<Guid>(c.arg(1)))) return no_interface;
            auto path=owner.item_path(c.arg(0));
            if (!path) return no_interface;
            paths->push_back(std::move(*path));
        } else {
            const auto count=Word(c.arg(0));
            if (!count || count>4096) return invalid;
            std::vector<Va> lists(count);
            m.read(c.arg(1),lists.data(),lists.size()*sizeof(Va));
            paths->reserve(count);
            std::size_t length{};
            for (const auto list : lists) {
                const auto name=shell_pidl::path(m,list);
                length+=name.size();
                if (length>4*1024*1024) return no_memory;
                const auto file=files.open(name,0,7,3,0x02000000);
                paths->push_back(files.final_name(*file));
            }
        }
        std::lock_guard lock(mutex);
        return collection(m,Kind::Array,std::move(paths),out);
    }

    // The paths in a result set are independent of the picker. Each fetched
    // item has its own COM identity and each enumerator has its own cursor.
    Word collection_call(Call& c,Object& object,unsigned slot) {
        auto& m=c.memory;
        const auto& paths=*object.paths;
        const auto count=Word(paths.size());
        if (object.kind==Kind::Array) {
            switch (slot) {
            case 6: {
                const auto mode=Word(c.arg(1)),mask=Word(c.arg(2));
                if (!c.arg(3)) return bad_pointer;
                if (mode!=1 && mode!=2) return invalid;
                Word bits=mode==1 ? mask : 0;
                for (const auto& path : paths) {
                    const auto flags=owner.item_attributes(path)&mask;
                    if (mode==1) bits&=flags;
                    else bits|=flags;
                }
                m.write(c.arg(3),bits);
                return 0;
            }
            case 7: m.write(c.arg(1),count); return 0;
            case 8: {
                const auto index=Word(c.arg(1));
                if (!c.arg(2)) return bad_pointer;
                m.write<Va>(c.arg(2),0);
                if (index>=count) return invalid;
                return owner.create_item(m,paths[index],c.arg(2));
            }
            case 9: return collection(m,Kind::Cursor,object.paths,c.arg(1));
            default: return not_implemented;
            }
        }
        const auto remaining=count-object.position;
        if (slot==4) {
            const auto requested=Word(c.arg(1));
            object.position+=std::min(requested,remaining);
            return requested>remaining;
        }
        if (slot==5) { object.position=0; return 0; }
        if (slot==6) return collection(m,Kind::Cursor,object.paths,c.arg(1),object.position);
        if (slot!=3) return invalid;
        const auto requested=Word(c.arg(1)),n=std::min(remaining,requested);
        const auto items=c.arg(2),fetched=c.arg(3);
        if (!items || (!fetched && requested!=1)) return bad_pointer;
        if (fetched) m.write<Word>(fetched,0);
        if (!n) return requested!=0;
        m.check_write(items,8*n);
        std::vector<Va> pending;
        pending.reserve(n);
        Scratch scratch{vm,vm.allocate(8)};
        if (!scratch.address) return no_memory;
        auto rollback=[&] { for (auto item : pending) owner.drop_item(m,item); };
        try {
            for (Word i=0;i<n;++i) {
                if (auto hr=owner.create_item(m,paths[object.position+i],scratch.address)) {
                    rollback();
                    return hr;
                }
                pending.push_back(m.read<Va>(scratch.address));
            }
            m.write(items,pending.data(),8*n);
            if (fetched) m.write(fetched,n);
        } catch (...) { rollback(); throw; }
        object.position+=n;
        return n<requested;
    }

    void drop(Call& c,Lock& lock,const std::shared_ptr<Sink>& sink) {
        sink->revoked=true;
        if (!sink->calls && sink->address) {
            const auto target=std::exchange(sink->address,0);
            invoke(c,lock,target,2,std::array{target});
        }
    }

    Word advise(Call& c,Lock& lock,Object& object) {
        const auto target=c.arg(1),out=c.arg(2);
        if (!target || !out) return invalid;
        c.memory.write<Word>(out,0);
        auto& state=*object.picker;
        if (!state.next_cookie) return no_memory;
        auto sink=std::make_shared<Sink>();
        const auto table=c.memory.read<Va>(target);
        if (!table || !c.memory.read<Va>(table+8) || !c.memory.read<Va>(table+16)) return invalid;
        invoke(c,lock,target,1,std::array{target});
        sink->address=target;
        if (!object.refs) { drop(c,lock,sink); return fail; }
        const auto cookie=state.next_cookie++;
        try {
            state.sinks.emplace(cookie,sink);
            c.memory.write(out,cookie);
        } catch (...) {
            state.sinks.erase(cookie);
            drop(c,lock,sink);
            throw;
        }
        return 0;
    }

    Word notify(Call& c,Lock& lock,Object& object,unsigned slot,Va argument=0) {
        auto& state=*object.picker;
        // A sink may unadvise itself or a later sink. Defer its final
        // Release until all currently executing notifications return.
        const auto snapshot=state.sinks;
        for (const auto& [cookie,sink] : snapshot) {
            if (sink->revoked) continue;
            const auto target=sink->address;
            const std::array args{target,object.self,argument};
            ++sink->calls;
            Word result;
            try { result=invoke(c,lock,target,slot,std::span(args).first(argument ? 3 : 2)); }
            catch (...) {
                if (!--sink->calls && sink->revoked) drop(c,lock,sink);
                throw;
            }
            if (!--sink->calls && sink->revoked) drop(c,lock,sink);
            if (state.closed) return *state.closed;
            if (slot==3 && result==1) return 1;
            if (slot==4 && result && result!=not_implemented) return result;
        }
        return 0;
    }

    String directory(const Picker& state) const {
        if (!state.directory.empty()) return state.directory;
        if (!state.default_directory.empty()) return state.default_directory;
        return files.current_directory();
    }

    Word folder_changed(Call& c,Lock& lock,Object& object,const String& path) {
        auto& state=*object.picker;
        if (!state.sinks.empty()) {
            Scratch temp{vm,vm.allocate(8)};
            if (!temp.address) return no_memory;
            if (const auto hr=owner.create_item(c.memory,path,temp.address)) return hr;
            const auto folder=c.memory.read<Va>(temp.address);
            Word result;
            try { result=notify(c,lock,object,4,folder); }
            catch (...) { owner.drop_item(c.memory,folder); throw; }
            owner.drop_item(c.memory,folder);
            if (state.closed) return *state.closed;
            if (result) return result;
        }
        state.directory=path;
        return notify(c,lock,object,5);
    }

    Word resolve(const Picker& state,View field,Paths& paths,bool& overwrite) {
        const auto entries=picker::names(field);
        if (entries.size()>1 && (!(state.options&multiple) || state.save)) return invalid;
        const auto base=directory(state);
        const bool folders=state.options&pick_folders;
        for (auto entry : entries) {
            if (entry.empty()) return invalid;
            const auto leaf=entry.substr(entry.find_last_of(u"\\/")+1);
            if (!folders && leaf.find(u'.')==String::npos && !state.extension.empty())
                entry+=u"."+state.extension;
            const bool rooted=entry.starts_with(u'\\') || entry.starts_with(u'/') || shell_paths::drive(entry);
            const auto path=files.absolute(rooted ? entry : base+u"\\"+entry);
            if (state.save && (state.options&4) && !state.types.empty() &&
                !shell_paths::match(View(path).substr(path.find_last_of(u'\\')+1),
                                    state.types[state.index-1].second,1)) return invalid;
            try {
                const auto meta=files.info(path);
                if (bool(meta.attributes&16)!=folders) return error(267);
                if ((state.options&no_readonly) && (meta.attributes&1)) return error(5);
                overwrite=state.save;
            } catch (const FileError& e) {
                if (e.code!=2 && e.code!=3) throw;
                if (folders || (state.options&file_required) || (e.code==3 && (state.options&path_required)))
                    throw;
            }
            paths.push_back(path);
        }
        return 0;
    }

    // https://learn.microsoft.com/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifiledialogevents-onfileok
    // A suggested name is never a user response. Only complete actions on the
    // standard offscreen controls can select a path or approve an overwrite.
    Word show(Call& c,Lock& lock,Object& object) {
        auto& state=*object.picker;
        if (state.showing) return unexpected;
        const auto parent=c.arg(1);
        state.showing=true;
        state.results.clear();
        state.closed.reset();
        struct End {
            Picker& state;
            ~End() { state.showing=false; state.accepting=false; state.selection.clear(); }
        } end{state};
        if (const auto hr=folder_changed(c,lock,object,directory(state))) return hr;
        if (state.closed) return *state.closed;
        if (!state.types.empty()) notify(c,lock,object,8);
        String field=state.suggested;
        while (!state.closed) {
            const auto title=state.title,button=state.button;
            String content=state.label;
            for (const auto& place : state.places) {
                if (!content.empty()) content+=u"  ";
                content+=place;
            }
            const auto choice=outside(lock,[&] {
                return owner.gui_.choose_path(c,parent,title,button,field,content);
            });
            if (state.closed) return *state.closed;
            if (!choice) return error(c.error());
            if (choice==2) return cancelled;
            Paths paths;
            bool overwrite=false;
            if (const auto hr=resolve(state,field,paths,overwrite)) return hr;
            if (paths.empty()) return invalid;
            if (overwrite) {
                const auto confirm=outside(lock,[&] { return owner.gui_.confirm_replace(c,parent,paths.front()); });
                if (state.closed) return *state.closed;
                if (!confirm) return error(c.error());
                if (confirm!=6) continue;
            }
            const auto& first=paths.front();
            const auto slash=first.find_last_of(u'\\');
            const auto parent_path=first.substr(0,std::max<std::size_t>(3,slash));
            if (fold_case(state.directory)!=fold_case(parent_path)) {
                if (const auto hr=folder_changed(c,lock,object,parent_path)) return hr;
                if (state.closed) return *state.closed;
            }
            state.suggested=first.substr(slash+1);
            state.selection=std::move(paths);
            notify(c,lock,object,6);
            if (state.closed) return *state.closed;
            state.accepting=true;
            const auto accept=notify(c,lock,object,3);
            state.accepting=false;
            if (state.closed) return *state.closed;
            if (accept==1) continue;
            state.results=state.selection;
            return 0;
        }
        return *state.closed;
    }

    Word configure(Call& c,Picker& state,unsigned slot) {
        const auto value=c.arg(1);
        switch (slot) {
        case 4: {
            if (!state.types.empty() || (state.options&pick_folders)) return unexpected;
            const auto count=Word(value);
            const auto address=c.arg(2);
            if (!count || count>1024 || !address || address>UINT64_MAX-16*count) return invalid;
            std::vector<std::pair<String,String>> types;
            for (Word i=0;i<count;++i) {
                auto name=text(c,c.memory.read<Va>(address+16*i));
                auto pattern=text(c,c.memory.read<Va>(address+16*i+8));
                if (name.empty() || pattern.empty()) return invalid;
                types.emplace_back(std::move(name),std::move(pattern));
            }
            state.types=std::move(types);
            return 0;
        }
        case 5:
            if (!Word(value) || Word(value)>state.types.size()) return invalid;
            state.index=Word(value);
            return 0;
        case 9: {
            const auto flags=Word(value);
            if ((flags&force_filesystem) && (flags&non_storage)) return invalid;
            if (state.save && (flags&(pick_folders|multiple))) return invalid;
            if ((flags&pick_folders) && !state.types.empty()) return unexpected;
            if (flags&(non_storage|0x2000)) return not_implemented;
            state.options=flags;
            return 0;
        }
        case 11: case 12: case 21: {
            auto path=owner.item_path(value);
            if (!path || !(files.info(*path).attributes&16)) return invalid;
            if (slot==11) state.default_directory=std::move(*path);
            if (slot==12) state.directory=std::move(*path);
            if (slot==21) {
                if (Word(c.arg(2))>1 || state.places.size()>=256) return invalid;
                if (Word(c.arg(2))) state.places.insert(state.places.begin(),std::move(*path));
                else state.places.push_back(std::move(*path));
            }
            return 0;
        }
        case 15: state.suggested=text(c,value); return 0;
        case 17: state.title=text(c,value); return 0;
        case 18: state.button=text(c,value); return 0;
        case 19: state.label=text(c,value); return 0;
        case 22: {
            auto extension=text(c,value);
            if (extension.find_first_of(u".\\/:")!=String::npos) return invalid;
            state.extension=std::move(extension);
            return 0;
        }
        case 27: {
            auto path=owner.item_path(value);
            if (!path) return invalid;
            const auto slash=path->find_last_of(u'\\');
            if (slash+1==path->size()) return invalid;
            state.directory=path->substr(0,std::max<std::size_t>(slash,3));
            state.suggested=path->substr(slash+1);
            return 0;
        }
        default: return not_implemented;
        }
    }

    Word picker_call(Call& c,Lock& lock,Object& object,unsigned slot) {
        auto& m=c.memory;
        auto& state=*object.picker;
        switch (slot) {
        case 3: return show(c,lock,object);
        case 6: m.write(c.arg(1),state.index); return 0;
        case 7: return advise(c,lock,object);
        case 8: {
            auto sink=state.sinks.extract(Word(c.arg(1)));
            if (sink.empty()) return no_connection;
            drop(c,lock,sink.mapped());
            return 0;
        }
        case 10: m.write(c.arg(1),state.options); return 0;
        case 13: return owner.create_item(m,directory(state),c.arg(1));
        case 14: case 20: {
            const auto out=c.arg(1);
            if (!out) return bad_pointer;
            m.write<Va>(out,0);
            const auto& paths=(slot==14 || state.accepting) ? state.selection : state.results;
            if (paths.empty() || (slot==20 && paths.size()!=1)) return fail;
            return owner.create_item(m,paths.front(),out);
        }
        case 16: return Word(owner.task_string(m,c.arg(1),state.suggested));
        case 23:
            if (!state.showing || state.closed) return unexpected;
            state.closed=Word(c.arg(1));
            return 0;
        case 25: return not_implemented;
        case 27: case 28: {
            if (state.save) break;
            const auto out=c.arg(1);
            if (!out) return bad_pointer;
            m.write<Va>(out,0);
            const auto& paths=(slot==28 || state.accepting) ? state.selection : state.results;
            if (paths.empty()) return fail;
            return collection(m,Kind::Array,std::make_shared<Paths>(paths),out);
        }
        default: break;
        }
        return configure(c,state,slot);
    }

    Word call(std::string_view name,Call& c) {
        if (name=="SHCreateShellItemArrayFromIDLists") return from_items(c,false);
        if (name=="SHCreateShellItemArrayFromShellItem") return from_items(c,true);
        if (!name.starts_with(prefix)) return not_implemented;
        name.remove_prefix(prefix.size());
        unsigned slot{};
        const auto parsed=std::from_chars(name.data(),name.data()+name.size(),slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=name.data()+name.size()) return invalid;
        Lock lock(mutex);
        auto it=objects.find(c.arg(0));
        if (it==objects.end()) return invalid;
        const auto object=it->second;
        if (slot>=counts[unsigned(object->kind)]) return invalid;
        if (!slot) {
            if (!c.arg(2)) return bad_pointer;
            c.memory.write<Va>(c.arg(2),0);
            if (!has_iid(object->kind,c.memory.read<Guid>(c.arg(1)))) return no_interface;
            c.memory.write(c.arg(2),object->self);
            ++object->refs;
            return 0;
        }
        if (slot==1) return ++object->refs;
        if (slot==2) {
            if (!--object->refs) {
                objects.erase(it);
                if (object->picker) {
                    auto& state=*object->picker;
                    state.closed=cancelled;
                    auto pending=std::move(state.sinks);
                    for (const auto& [cookie,sink] : pending) drop(c,lock,sink);
                }
            }
            return object->refs;
        }
        if (!object->picker) return collection_call(c,*object,slot);
        return picker_call(c,lock,*object,slot);
    }
};

void Com::bind_dialogs(const RegisterService& service) {
    dialogs_=std::make_shared<Dialogs>(*this);
    for (unsigned i=0;i<dialogs_->slots.size();++i)
        dialogs_->slots[i]=service(std::string(prefix)+std::to_string(i));
    add_class(open_class,[state=dialogs_](Call& c,const Guid& iid,Va out) {
        return state->create(c,Kind::Open,iid,out);
    });
    add_class(save_class,[state=dialogs_](Call& c,const Guid& iid,Va out) {
        return state->create(c,Kind::Save,iid,out);
    });
}

Va Com::dialog_call(std::string_view name,Call& c) {
    if (!dialogs_) return no_interface;
    try { return dialogs_->call(name,c); }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const FileError& e) { return error(e.code); }
    catch (const picker::Failure& failure) { return error(failure.system); }
    catch (const std::bad_alloc&) { return no_memory; }
}

} // namespace transmute::win64
