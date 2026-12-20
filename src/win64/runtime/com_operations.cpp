#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/gui/gui.hpp"
#include "win64/runtime/com_file.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <charconv>
#include <thread>
#include <string>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
using Guid=std::array<std::uint8_t,16>;
using String=std::u16string;
using View=std::u16string_view;
constexpr Guid clsid{0x75,0x55,0xd0,0x3a,0x57,0x88,0x50,0x48,0x92,0x77,0x11,0xb8,0x5b,0xdb,0x8e,9};
constexpr Guid iid{0x5f,0xab,0x7a,0x94,0x5c,0x0a,0x13,0x4c,0xb4,0xd6,0x4b,0xf7,0x83,0x6f,0xc9,0xf8};
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid array_iid{0x6d,0xa7,0x3e,0xb6,0x85,0x1f,0x6f,0x45,0xa1,0x9c,0x48,0x15,0x9e,0xfa,0x85,0x8b};
constexpr Guid enum_iid{0x33,0x90,0x62,0x70,0x63,0xe3,0x28,0x4a,0xa5,0x67,0x0d,0xb7,0x80,0x06,0xe6,0xd7};
constexpr Word invalid=0x80070057,bad_pointer=0x80004003,no_interface=0x80004002;
constexpr Word no_memory=0x8007000e,not_implemented=0x80004001,unexpected=0x8000ffff;
constexpr Word no_connection=0x80040200,wrong_thread=0x8001010e;
constexpr Word no_confirm=0x10,rename_collision=8,undo=0x40;
constexpr std::string_view prefix="COM.Operation.";
struct Failure { Word hr; };
enum class Action { Rename, Move, Copy, Delete, New };

Word error(Word code) { return 0x80070000u|(code&0xffff); }
bool failed(Word hr) { return (hr>>31)!=0; }
template<class... Args> Word method(Call& c,Va self,unsigned slot,Args... args) {
    const auto table=c.memory.read<Va>(self);
    if (!table || table>UINT64_MAX-8*slot) throw Failure{bad_pointer};
    const auto target=c.memory.read<Va>(table+8*slot);
    if (!target) throw Failure{bad_pointer};
    return Word(c.callback(target,std::array<Va,1+sizeof...(Args)>{self,Va(args)...}));
}

template<class Run,class Cleanup> Word balanced(Run run,Cleanup cleanup) {
    Word result;
    try { result=run(); }
    catch (...) {
        cleanup();
        throw;
    }
    cleanup();
    return result;
}

struct Scratch {
    VirtualMemory& vm;
    Va address;
    Scratch(VirtualMemory& vm,Va length) : vm(vm),address(vm.allocate(length,true)) {
        if (!address) throw std::bad_alloc();
    }
    ~Scratch() { vm.release(address); }
};

bool leaf(View name) {
    return !name.empty() && name.size()<=255 && !name.ends_with(u'.') && !name.ends_with(u' ') &&
           name.find_first_of(u"\\/:?*<>|\"")==View::npos &&
           !std::ranges::any_of(name,[](char16_t ch) { return ch<32; });
}

String child(View folder,View name) {
    String value(folder);
    if (!value.ends_with(u'\\')) value+=u'\\';
    value+=name;
    return value;
}

struct Advice {
    Va sink{};
    unsigned calls{};
    bool revoked{};
};

struct Job {
    Action kind{};
    Va item{},folder{},sink{};
    String source,directory,name,model;
    Word attributes{};
};

struct Batch {
    VirtualMemory& vm;
    Va self{};
    std::thread::id host=std::this_thread::get_id();
    Word thread{},references{1},calls{},flags{0x240},cookie{};
    bool running{},queuing{},aborted{};
    Va parent{};
    String message;
    std::vector<Job> pending;
    std::map<Word,std::shared_ptr<Advice>> listeners;
    explicit Batch(VirtualMemory& vm) : vm(vm) {}
    ~Batch() { if (self) vm.release(self); }
};
} // namespace

// https://learn.microsoft.com/windows/win32/api/shobjidl_core/nn-shobjidl_core-ifileoperation
// Operations use the simulated process prefix and the existing Win32 file
// share table. No operation delegates to the host shell. A batch belongs to
// its creating guest thread. Only the identity map is shared across threads.
struct Com::Operations {
    Com& owner;
    Files& files;
    VirtualMemory& vm;
    std::array<Va,23> methods{};
    std::mutex mutex;
    std::map<Va,std::shared_ptr<Batch>> objects;

    explicit Operations(Com& com) : owner(com),files(*com.files_),vm(com.vm_) {}

    Word create(Call& c,const Guid& wanted,Va output) {
        if (!output) return bad_pointer;
        auto& m=c.memory;
        m.write<Va>(output,0);
        if (wanted!=iid && wanted!=unknown) return no_interface;
        auto batch=std::make_shared<Batch>(vm);
        batch->thread=c.thread_id();
        const auto address=batch->self=vm.allocate(8+sizeof(methods));
        if (!address) return no_memory;
        m.write(address,address+8);
        m.write(address+8,methods);
        std::lock_guard lock(mutex);
        objects.emplace(address,batch);
        try { m.write(output,address); }
        catch (...) { objects.erase(address); throw; }
        return 0;
    }

    static void release(Call& c,const Job& job) {
        for (auto object : {job.sink,job.folder,job.item}) if (object) method(c,object,2);
    }

    static void retire(Call& c,Batch& batch) {
        auto jobs=std::move(batch.pending);
        auto listeners=std::move(batch.listeners);
        for (const auto& job : jobs) release(c,job);
        for (const auto& [cookie,listener] : listeners) method(c,listener->sink,2);
    }

    Word advise(Call& c,Batch& batch) {
        const auto sink=c.arg(1),out=c.arg(2);
        if (!sink || !out) return bad_pointer;
        c.memory.write<Word>(out,0);
        if (batch.listeners.size()>=256) return no_memory;
        auto entry=std::make_shared<Advice>();
        entry->sink=sink;
        method(c,sink,1);
        Word cookie{};
        try {
            do { cookie=++batch.cookie; } while (!cookie || batch.listeners.contains(cookie));
            batch.listeners.emplace(cookie,entry);
            c.memory.write(out,cookie);
        } catch (...) {
            batch.listeners.erase(cookie);
            method(c,sink,2);
            throw;
        }
        return 0;
    }

    Word unadvise(Call& c,Batch& batch,Word cookie) {
        auto it=batch.listeners.find(cookie);
        if (it==batch.listeners.end()) return no_connection;
        auto listener=it->second;
        batch.listeners.erase(it);
        listener->revoked=true;
        if (!listener->calls) method(c,listener->sink,2);
        return 0;
    }

    // Snapshot advice records, not guest pointers. Unadvise may be called
    // recursively by the sink currently running or by another sink.
    template<class... Args>
    Word notify(Call& c,Batch& batch,Va individual,unsigned slot,Args... args) {
        std::vector<std::shared_ptr<Advice>> snapshot;
        snapshot.reserve(batch.listeners.size());
        for (const auto& [cookie,entry] : batch.listeners) snapshot.push_back(entry);
        for (const auto& entry : snapshot) {
            if (entry->revoked) continue;
            ++entry->calls;
            const auto hr=balanced([&] { return method(c,entry->sink,slot,args...); },[&] {
                if (!--entry->calls && entry->revoked) method(c,entry->sink,2);
            });
            if (failed(hr)) return hr;
        }
        return individual ? method(c,individual,slot,args...) : 0u;
    }

    String item_name(Call& c,Va item) {
        if (!item) throw Failure{bad_pointer};
        if (auto name=owner.item_path(item)) return files.absolute(*name);
        // A guest-provided IShellItem may return a filesystem path through
        // GetDisplayName(SIGDN_FILESYSPATH). Its result uses the task allocator.
        Scratch scratch(vm,8);
        const auto hr=method(c,item,5,0x80058000u,scratch.address);
        if (failed(hr)) throw Failure{hr};
        const auto address=c.memory.read<Va>(scratch.address);
        if (!address) throw Failure{bad_pointer};
        String path;
        balanced([&] {
            path=files.absolute(stream_files::name(c,address));
            return 0u;
        },[&] {
            const std::array args{address};
            Call free(c.memory,args);
            owner.allocator("CoTaskMemFree",free);
        });
        return path;
    }

    // Keep an independent COM reference to every object until its last
    // notification. No prefix, identity or shell-item lock spans a callback.
    Word queue(Call& c,Batch& batch,unsigned slot,Va member=0) {
        if (batch.pending.size()>=4096) return no_memory;
        Job job;
        job.kind=Action((slot-12)/2);
        Va name{};
        if (job.kind!=Action::New) {
            job.item=member ? member : c.arg(1);
            job.source=item_name(c,job.item);
            if (job.source.size()<=3) return error(5);
        }
        switch (job.kind) {
        case Action::Rename:
            job.directory=job.source.substr(0,job.source.rfind(u'\\')+1);
            name=c.arg(2);
            job.sink=member ? 0 : c.arg(3);
            break;
        case Action::Copy:
        case Action::Move:
            job.folder=c.arg(2);
            name=member ? 0 : c.arg(3);
            job.sink=member ? 0 : c.arg(4);
            if (!name) job.name=job.source.substr(job.source.rfind(u'\\')+1);
            break;
        case Action::Delete:
            job.sink=member ? 0 : c.arg(2);
            break;
        case Action::New:
            job.folder=c.arg(1);
            job.attributes=Word(c.arg(2));
            if (job.attributes&~0x21b7u) return not_implemented;
            name=c.arg(3);
            if (c.arg(4)) {
                if (job.attributes&0x10) return not_implemented;
                job.model=files.absolute(stream_files::name(c,c.arg(4)));
            }
            job.sink=c.arg(5);
            break;
        }
        if (name) job.name=stream_files::name(c,name);
        if (job.kind!=Action::Delete && !leaf(job.name)) return invalid;
        if (job.kind!=Action::Delete && job.kind!=Action::Rename) {
            job.directory=item_name(c,job.folder);
            if (!(files.info(job.directory).attributes&0x10)) return error(267);
        }
        Job held;
        try {
            if (job.item) { method(c,job.item,1); held.item=job.item; }
            if (job.folder) { method(c,job.folder,1); held.folder=job.folder; }
            if (job.sink) { method(c,job.sink,1); held.sink=job.sink; }
            batch.pending.push_back(std::move(job));
        } catch (...) {
            release(c,held);
            throw;
        }
        return 0;
    }

    // https://learn.microsoft.com/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifileoperation-copyitems
    // Always use IUnknown::QueryInterface. The same enumeration path must
    // accept a virtual picker result, a guest implementation or its proxy.
    Word enumerate(Call& c,Batch& batch,unsigned slot) {
        const auto source=c.arg(1);
        if (!source) return bad_pointer;
        Scratch scratch(vm,40);
        const auto type=scratch.address,out=type+16,where=out+8,count=where+8;
        auto& m=c.memory;
        auto query=[&](const Guid& id) {
            m.write(type,id);
            m.write<Va>(out,0);
            return method(c,source,0,type,out);
        };
        auto hr=query(array_iid);
        const auto cursor=hr==no_interface;
        if (cursor) hr=query(enum_iid);
        if (failed(hr)) return hr;
        const auto items=m.read<Va>(out);
        if (!items) return unexpected;
        return balanced([&]() -> Word {
            Word size=4097;
            if (!cursor) {
                m.write<Word>(count,0);
                const auto status=method(c,items,7,count);
                if (failed(status)) return status;
                size=m.read<Word>(count);
                if (size>4096-batch.pending.size()) return no_memory;
            }
            for (Word i=0;i<size;++i) {
                m.write<Va>(where,0);
                m.write<Word>(count,0);
                const auto status=cursor ? method(c,items,3,1,where,count) : method(c,items,8,i,where);
                if (failed(status)) return status;
                const auto member=m.read<Va>(where);
                if (cursor && status==1 && !member && !m.read<Word>(count)) return 0;
                if (!member) return unexpected;
                const auto queued=balanced([&] {
                    if (status || (cursor && m.read<Word>(count)!=1)) return unexpected;
                    return queue(c,batch,slot-1,member);
                },[&] { method(c,member,2); });
                if (failed(queued)) return queued;
            }
            return 0;
        },[&] { method(c,items,2); });
    }

    Word enqueue(Call& c,Batch& batch,unsigned slot) {
        // A failed enumeration rejects only this request. Jobs successfully
        // queued before the call must remain available to PerformOperations.
        const auto start=batch.pending.size();
        bool complete{};
        batch.queuing=true;
        return balanced([&] {
            const auto hr=(slot&1) ? enumerate(c,batch,slot) : queue(c,batch,slot);
            complete=!failed(hr);
            return hr;
        },[&] {
            if (!complete) {
                while (batch.pending.size()>start) {
                    auto job=std::move(batch.pending.back());
                    batch.pending.pop_back();
                    release(c,job);
                }
            }
            batch.queuing=false;
        });
    }

    bool exists(View name) {
        try { files.info(name); return true; }
        catch (const FileError& e) { if (e.code==2) return false; throw; }
    }

    void unique_name(Job& job) {
        if (!exists(child(job.directory,job.name))) return;
        auto at=job.name.rfind(u'.');
        if (at==String::npos || !at || (job.attributes&0x10)) at=job.name.size();
        const auto stem=job.name.substr(0,at),extension=job.name.substr(at);
        for (unsigned index=2;index<=4096;++index) {
            auto proposed=stem+u" ("+utf16(std::to_string(index))+u")"+extension;
            if (!leaf(proposed)) throw Failure{error(206)};
            if (!exists(child(job.directory,proposed))) {
                job.name=std::move(proposed);
                return;
            }
        }
        throw Failure{error(80)};
    }

    Word execute(Call& c,const Job& job,Word flags,Va out) {
        const auto target=child(job.directory,job.name);
        // Never present a permanent operation as an undoable deletion.
        // Overwrites are possible only with explicit no-confirmation and
        // never after a collision rename (which races other writers).
        const bool replace=(flags&no_confirm) && !(flags&(rename_collision|undo));
        switch (job.kind) {
        case Action::Delete:
            if (flags&undo) return not_implemented;
            files.remove(job.source,(files.info(job.source).attributes&0x10)!=0);
            return 0;
        case Action::Copy:
            files.copy(job.source,target,!replace);
            break;
        case Action::Move:
        case Action::Rename:
            files.move(job.source,target,replace);
            break;
        case Action::New:
            if (job.attributes&0x10) files.make_directory(target);
            else if (!job.model.empty()) files.copy(job.model,target,true);
            else files.open(target,stream_files::write,0,1,job.attributes);
            break;
        }
        return owner.create_item(c.memory,target,out);
    }

    Word report(Call& c,Batch& batch,const Job& job,Va name,Va model,bool post,Word status=0,Va result=0) {
        const auto call=[&](unsigned slot,auto... args) {
            return notify(c,batch,job.sink,slot,0,args...);
        };
        switch (job.kind) {
        case Action::Rename:
            return post ? call(6,job.item,name,status,result) : call(5,job.item,name);
        case Action::Move:
        case Action::Copy: {
            const auto pre=job.kind==Action::Move ? 7u : 9u;
            return post ? call(pre+1,job.item,job.folder,name,status,result)
                        : call(pre,job.item,job.folder,name);
        }
        case Action::Delete:
            return post ? call(12,job.item,status,0) : call(11,job.item);
        case Action::New:
            return post ? call(14,job.folder,name,model,job.attributes,status,result)
                        : call(13,job.folder,name);
        }
        return invalid;
    }

    Word perform_one(Call& c,Batch& batch,Job& job) {
        if ((batch.flags&rename_collision) && job.kind!=Action::Delete) unique_name(job);
        const auto bytes=(job.name.size()+1)*2;
        Scratch scratch(vm,8+bytes+(job.model.size()+1)*2);
        const auto name=job.name.empty() ? 0 : scratch.address+8;
        const auto model=job.model.empty() ? 0 : scratch.address+8+bytes;
        if (name) c.memory.write(name,job.name.c_str(),bytes);
        const auto pre=report(c,batch,job,name,model,false);
        if (failed(pre)) return pre;
        // A sink controls neither the destination nor the post-operation
        // text by modifying the borrowed pre-operation notification buffers.
        if (name) c.memory.write(name,job.name.c_str(),bytes);
        if (model) c.memory.write(model,job.model.c_str(),(job.model.size()+1)*2);
        Word hr;
        try { hr=execute(c,job,batch.flags,scratch.address); }
        catch (const FileError& e) { hr=error(e.code); }
        const auto result=failed(hr) || job.kind==Action::Delete ? 0 : c.memory.read<Va>(scratch.address);
        const auto post=balanced([&] {
            return report(c,batch,job,name,model,true,hr,result);
        },[&] { if (result) owner.drop_item(c.memory,result); });
        return failed(hr) ? hr : post;
    }

    Word perform(Call& c,Batch& batch) {
        auto jobs=std::exchange(batch.pending,{});
        batch.running=true;
        batch.aborted=false;
        return balanced([&] {
            Word hr{};
            try {
                hr=notify(c,batch,0,3);
                const auto total=Word(jobs.size());
                if (!failed(hr)) hr=notify(c,batch,0,15,total,0);
                for (Word i=0;i<total && !failed(hr);++i) {
                    hr=perform_one(c,batch,jobs[i]);
                    if (!failed(hr)) hr=notify(c,batch,0,15,total,i+1);
                }
            } catch (const FileError& e) { hr=error(e.code); }
              catch (const Failure& e) { hr=e.hr; }
              catch (const MemoryFault&) { hr=bad_pointer; }
              catch (const std::bad_alloc&) { hr=no_memory; }
            batch.aborted=failed(hr);
            notify(c,batch,0,4,hr);
            return hr;
        },[&] {
            batch.running=false;
            for (const auto& job : jobs) release(c,job);
        });
    }

    Word invoke(Call& c,Batch& batch,unsigned slot) {
        if (slot==22) {
            if (!c.arg(1)) return bad_pointer;
            c.memory.write<Word>(c.arg(1),batch.aborted);
            return 0;
        }
        if (slot==4) return unadvise(c,batch,Word(c.arg(1)));
        if (batch.running || batch.queuing) return unexpected;
        switch (slot) {
        case 3: return advise(c,batch);
        case 5: {
            // Silent, no-confirmation, no-error-UI, no-confirm-mkdir,
            // rename-on-collision and early failure. Recycle/undo requires
            // storage outside the operation queue and is unsupported.
            const auto flags=Word(c.arg(1));
            if (flags&~0x0010061cu) return not_implemented;
            batch.flags=flags;
            return 0;
        }
        case 6:
            batch.message=c.arg(1) ? stream_files::name(c,c.arg(1)) : String{};
            return 0;
        case 9: {
            const std::array args{c.arg(1)};
            Call nested(c.memory,args);
            if (args[0] && !owner.gui_.dispatch("IsWindow",nested).value_or(0)) return error(1400);
            batch.parent=args[0];
            return 0;
        }
        case 12: case 13: case 14: case 15: case 16: case 17: case 18: case 19: case 20:
            return enqueue(c,batch,slot);
        case 21: return perform(c,batch);
        default: return not_implemented;
        }
    }

    Word call(std::string_view name,Call& c) {
        name.remove_prefix(prefix.size());
        unsigned slot{};
        const auto end=name.data()+name.size();
        const auto parsed=std::from_chars(name.data(),end,slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=end || slot>=methods.size()) return not_implemented;
        std::unique_lock lock(mutex);
        auto it=objects.find(c.arg(0));
        if (it==objects.end()) return bad_pointer;
        const auto object=it->second;
        if (object->host!=std::this_thread::get_id() || object->thread!=c.thread_id()) return wrong_thread;
        if (!slot) {
            if (!c.arg(1) || !c.arg(2)) return bad_pointer;
            const auto wanted=c.memory.read<Guid>(c.arg(1));
            c.memory.write<Va>(c.arg(2),0);
            if (wanted!=iid && wanted!=unknown) return no_interface;
            c.memory.write(c.arg(2),object->self);
            ++object->references;
            return 0;
        }
        if (slot==1) return ++object->references;
        if (slot==2) {
            if (--object->references) return object->references;
            objects.erase(it);
            lock.unlock();
            if (!object->calls) retire(c,*object);
            return 0;
        }
        ++object->calls;
        lock.unlock();
        return balanced([&] { return invoke(c,*object,slot); },[&] {
            if (!--object->calls && !object->references) retire(c,*object);
        });
    }
};

void Com::bind_operations(const RegisterService& service) {
    operations_=std::make_shared<Operations>(*this);
    for (unsigned i=0;i<operations_->methods.size();++i)
        operations_->methods[i]=service(std::string(prefix)+std::to_string(i));
    add_class(clsid,[state=operations_](Call& c,const Guid& iid,Va out) {
        return state->create(c,iid,out);
    });
}

Va Com::operation_call(std::string_view name,Call& c) {
    if (!operations_) return not_implemented;
    try { return operations_->call(name,c); }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const Failure& e) { return e.hr; }
    catch (const FileError& e) { return error(e.code); }
    catch (const std::bad_alloc&) { return no_memory; }
}

} // namespace transmute::win64
