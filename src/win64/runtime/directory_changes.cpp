#include "win64/runtime/directory_changes.hpp"

#include "win64/abi/call.hpp"
#include "win64/host/darwin/directory_changes.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace transmute::win64 {
namespace {
using Observer=darwin::DirectoryObserver;
using Word=std::uint32_t;
constexpr Va first=0xd0000, limit=0xe0000, token_mask=0xfffff;
constexpr Word pending_status=0x103, cancelled=0xc0000120, inaccessible=0xc0000005;
constexpr unsigned max_requests=16384, max_bytes=16*1024*1024;
constexpr Word file_name=1,dir_name=2,attributes=4,size=8,last_write=16,last_access=32,creation=64,security=256;
constexpr Word metadata=attributes|size|last_write|last_access|creation|security;

void validate_filter(Word filter) {
    if (!filter || (filter & ~(metadata|file_name|dir_name)))
        throw FileError(87,"invalid directory change filter");
}

bool modified(const Observer::Entry& a,const Observer::Entry& b,Word mask) {
    return ((mask & attributes) && a.attributes!=b.attributes) ||
           ((mask & size) && a.size!=b.size) ||
           ((mask & last_write) && a.write_time!=b.write_time) ||
           ((mask & last_access) && a.access_time!=b.access_time) ||
           ((mask & creation) && a.creation_time!=b.creation_time) ||
           ((mask & security) && (a.mode!=b.mode || a.owner!=b.owner || a.group!=b.group));
}

bool renamed(const Observer::Entry& a,const Observer::Entry& b) {
    // A recursive scan uses relative paths. A moved ancestor changes those
    // paths without renaming any entries inside the ancestor.
    auto leaf=[](std::u16string_view name) { return name.substr(name.rfind(u'\\')+1); };
    return a.parent!=b.parent || leaf(a.name)!=leaf(b.name);
}

struct Request {
    Memory* memory{};
    Va buffer{}, count{}, overlap{};
    Word length{};
    CompletionPorts::Binding completion;
    std::function<void()> signal;
    std::function<void(unsigned,unsigned)> apc;
    std::thread::id issuer{std::this_thread::get_id()};
    unsigned error{};
    bool done{};
};

struct Watch {
    std::unique_ptr<Observer> observer;
    Observer::Snapshot previous;
    Va id{};
    Word filter{}, capacity{};
    bool subtree{}, manual{}, recorded{}, overflow{};
    unsigned failure{};
    std::shared_ptr<std::atomic_bool> ready=std::make_shared<std::atomic_bool>(false);
    std::function<void()> wake;
    std::deque<std::shared_ptr<Request>> requests;
    std::vector<std::uint8_t> changes;
    std::size_t last{};

    void signal() {
        ready->store(true);
        if (wake) wake();
    }

    void append(Word action,const std::u16string& name) {
        if (manual) {
            if (ready->load()) recorded=true;
            else signal();
            return;
        }
        if (overflow) return;
        const Word name_bytes=Word(name.size()*2);
        const auto offset=changes.size();
        const auto bytes=(12+name_bytes+3)&~3u;
        if (bytes>capacity-offset) {
            // The first call fixes the kernel buffer size for this handle.
            // A partial sequence, especially half a rename, is never valid.
            changes.clear();
            overflow=true;
            return;
        }
        changes.resize(offset+bytes);
        if (offset) {
            const Word next=Word(offset-last);
            std::memcpy(changes.data()+last,&next,sizeof(next));
        }
        last=offset;
        auto* record=changes.data()+offset;
        std::memcpy(record+4,&action,4);
        std::memcpy(record+8,&name_bytes,4);
        std::memcpy(record+12,name.data(),name_bytes);
    }

    void update() {
        auto current=observer->snapshot();
        for (const auto& [id,old]:previous) {
            const auto i=current.find(id);
            const auto names=filter & ((old.attributes & 16) ? dir_name : file_name);
            if (i==current.end()) {
                if (names) append(2,old.name);
            } else if (renamed(old,i->second)) {
                if (names) {
                    append(4,old.name);
                    append(5,i->second.name);
                }
            } else if (modified(old,i->second,filter)) append(3,old.name);
        }
        for (const auto& [id,entry]:current)
            if (!previous.contains(id) && (filter & ((entry.attributes & 16) ? dir_name : file_name)))
                append(1,entry.name);
        previous=std::move(current);
    }
};
} // namespace

struct DirectoryChanges::Impl {
    Files& files;
    CompletionPorts& ports;
    FileApi::Events events;
    FileApi::Apcs apcs;
    std::mutex mutex;
    std::condition_variable changed;
    std::unique_ptr<darwin::DirectoryQueue> queue;
    std::map<Va,Watch> watches;
    std::thread worker;
    Va next{first}, generation{};
    std::size_t snapshots{}, outstanding{};
    bool stopping{};

    Impl(Files& files,CompletionPorts& ports) : files(files),ports(ports) {}

    void finish(Watch& watch,Request& r,unsigned error,bool deferred=true) {
        Word bytes=error || watch.changes.size()>r.length ? 0 : Word(watch.changes.size());
        try {
            if (bytes) r.memory->write(r.buffer,watch.changes.data(),bytes);
            if (!r.overlap) r.memory->write(r.count,bytes);
        } catch (const MemoryFault&) { error=998; bytes=0; }
        Word status=!error ? 0 : error==995 ? cancelled : error==998 ? inaccessible : 0xc0000001;
        if (r.overlap) {
            try { r.memory->write(r.overlap,std::array<Va,2>{status,bytes}); }
            catch (const MemoryFault&) { status=inaccessible; error=998; bytes=0; }
        }
        r.error=error;
        r.done=true;
        --outstanding;
        changed.notify_all();
        if (r.signal) r.signal();
        if (r.apc) r.apc(error,bytes);
        if (!(r.completion.modes & 2)) watch.signal();
        if (r.completion.port) ports.complete(r.completion,r.overlap,bytes,status,deferred);
    }

    void deliver(Watch& watch,bool deferred) {
        if (watch.requests.empty() || (watch.changes.empty() && !watch.overflow)) return;
        auto r=watch.requests.front();
        watch.requests.pop_front();
        finish(watch,*r,0,deferred);
        watch.changes.clear();
        watch.overflow=false;
    }

    void end(Watch& watch,unsigned error) {
        watch.observer.reset();
        watch.failure=error;
        watch.signal();
        for (auto& r:watch.requests) finish(watch,*r,error);
        watch.requests.clear();
    }

    void stop() {
        std::lock_guard lock(mutex);
        if (stopping) return;
        stopping=true;
        for (auto& [token,watch]:watches) end(watch,995);
        watches.clear();
        if (queue) queue->interrupt();
    }

    void observe() {
        try {
            for (;;) {
                const auto ids=queue->wait();
                std::lock_guard lock(mutex);
                if (stopping || ids.empty()) return;
                for (auto id:ids) {
                    auto i=watches.find(id & token_mask);
                    if (i==watches.end() || i->second.id!=id || i->second.failure) continue;
                    auto& watch=i->second;
                    try {
                        ++snapshots;
                        watch.update();
                        deliver(watch,true);
                    } catch (const FileError& e) { end(watch,e.code); }
                }
            }
        } catch (...) {
            // A failed native queue must never strand a synchronous guest.
            stop();
        }
    }

    Watch& start(Va handle,std::shared_ptr<File> directory,Word mask,bool subtree,Word length) {
        if (stopping) throw FileError(995,"directory observer stopping");
        Watch* previous=nullptr;
        if (auto i=watches.find(handle); i!=watches.end()) {
            auto& w=i->second;
            if (w.failure) throw FileError(w.failure,"directory observation lost");
            if (w.filter==mask && w.subtree==subtree) return w;
            if (!w.requests.empty()) throw FileError(87,"conflicting simultaneous change filters");
            length=w.capacity;
            previous=&w;
        }
        if (!queue) queue=std::make_unique<darwin::DirectoryQueue>();
        Watch watch;
        watch.id=(++generation<<20)|handle;
        watch.filter=mask;
        watch.subtree=subtree;
        watch.capacity=length;
        watch.manual=owns(handle);
        watch.observer=std::make_unique<Observer>(*queue,files,std::move(directory),watch.id,subtree,mask & metadata);
        watch.previous=watch.observer->snapshot();
        ++snapshots;
        if (previous) {
            // Consumers can widen their scope when rearming. Subscribe first,
            // then drain the old scope, including vnode events still in flight.
            previous->update();
            ++snapshots;
            watch.changes=std::move(previous->changes);
            watch.last=previous->last;
            watch.overflow=previous->overflow;
            watch.ready=previous->ready;
            watch.wake=std::move(previous->wake);
        }
        if (!worker.joinable()) {
            try { worker=std::thread([this] { observe(); }); }
            catch (const std::system_error&) { throw FileError(8,"start directory observer"); }
        }
        return watches.insert_or_assign(handle,std::move(watch)).first->second;
    }

    Wait wait_for(std::shared_ptr<Request> request,bool synchronous) {
        return [this,r=std::move(request),synchronous] {
            std::unique_lock lock(mutex);
            changed.wait(lock,[&] { return r->done; });
            if (synchronous && r->error) throw FileError(r->error,"directory notification failed");
        };
    }
};

DirectoryChanges::DirectoryChanges(Files& files,CompletionPorts& ports) : impl_(std::make_unique<Impl>(files,ports)) {}
DirectoryChanges::~DirectoryChanges() {
    request_stop();
    if (impl_->worker.joinable()) impl_->worker.join();
}

void DirectoryChanges::bind(FileApi::Events events, FileApi::Apcs apcs) {
    std::lock_guard lock(impl_->mutex);
    impl_->events=std::move(events);
    impl_->apcs=std::move(apcs);
}

bool DirectoryChanges::owns(Va h) { return h>=first && h<limit; }

WaitSource DirectoryChanges::wait_source(Va handle,std::function<void()> wake) {
    std::lock_guard lock(impl_->mutex);
    auto i=impl_->watches.find(handle);
    if (i==impl_->watches.end()) return {{},6};
    auto& w=i->second;
    w.wake=std::move(wake);
    return {[ready=w.ready] { return ready->load(); },0};
}

Va DirectoryChanges::change_notification(std::string_view name,Call& c) {
    auto& api=*impl_;
    std::lock_guard lock(api.mutex);
    if (name.starts_with("FindFirst")) {
        const auto filter=Word(c.arg(2));
        validate_filter(filter);
        if (!c.arg(0)) throw FileError(87,"missing notification directory");
        auto path=name.ends_with('W') ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
        auto dir=api.files.open(path,1,7,3,0x02000000);
        for (Va n=first;n<limit;++n) {
            auto handle=api.next++;
            if (api.next==limit) api.next=first;
            if (api.watches.contains(handle)) continue;
            api.start(handle,std::move(dir),filter,Word(c.arg(1))!=0,0);
            return handle;
        }
        throw FileError(4,"too many change notifications");
    }
    const auto handle=c.arg(0);
    auto i=api.watches.find(handle);
    if (!owns(handle) || i==api.watches.end()) throw FileError(6,"invalid change handle");
    auto& watch=i->second;
    if (name=="FindCloseChangeNotification") {
        api.end(watch,995);
        api.watches.erase(i);
    } else {
        if (watch.failure) throw FileError(watch.failure,"change notification lost");
        watch.ready->store(watch.recorded);
        watch.recorded=false;
    }
    return 1;
}

DirectoryChanges::Wait DirectoryChanges::read(std::shared_ptr<File> directory, CompletionPorts::Binding binding,
                                              unsigned access,Call& c) {
    auto& api=*impl_;
    const auto handle=c.arg(0);
    const auto mask=Word(c.arg(4));
    validate_filter(mask);
    if (!(access & 1)) throw FileError(5,"directory listing not granted");
    if (!(directory->info().attributes & 16)) throw FileError(267,"not a directory");
    const auto length=Word(c.arg(2));
    if (!length || length>max_bytes) throw FileError(length ? 8 : 87,"directory notification buffer size");
    if (!c.arg(1) || (c.arg(1)&3)) throw FileError(998,"misaligned directory notification buffer");
    c.memory.check_write(c.arg(1),length);
    auto r=std::make_shared<Request>();
    r->memory=&c.memory;
    r->buffer=c.arg(1);
    r->length=length;
    r->count=c.arg(5);
    r->overlap=binding.overlapped ? c.arg(6) : 0;
    r->completion=std::move(binding);
    std::lock_guard lock(api.mutex);
    if (api.outstanding>=max_requests) throw FileError(1816,"directory request limit");
    if (r->completion.overlapped) {
        if (!r->overlap) throw FileError(87,"async directory change requires OVERLAPPED");
        c.memory.check_write(r->overlap,16);
        if (auto i=api.watches.find(handle);i!=api.watches.end())
            for (const auto& other:i->second.requests)
                if (other->overlap==r->overlap) throw FileError(87,"pending OVERLAPPED reused");
        if (const auto callback=c.arg(7)) {
            if (r->completion.port) throw FileError(87,"APC and completion port conflict");
            if (!api.apcs || !(r->apc=api.apcs(callback,r->overlap)))
                throw FileError(8,"queue directory completion APC");
        } else {
            const Va event=c.memory.read<Va>(r->overlap+24);
            if (event & 1) r->completion.port.reset();
            if (auto h=event & ~Va(1))
                if (!api.events || !(r->signal=api.events(h))) throw FileError(6,"invalid completion event");
        }
    } else {
        if (!r->count) throw FileError(87,"missing synchronous byte count");
        c.memory.check_write(r->count,4);
    }
    auto& watch=api.start(handle,std::move(directory),mask,Word(c.arg(3))!=0,length);
    auto wait=r->overlap ? Wait{} : api.wait_for(r,true);
    watch.requests.push_back(r);
    try {
        if (r->overlap) c.memory.write(r->overlap,std::array<Va,2>{pending_status,0});
    } catch (...) { watch.requests.pop_back(); throw; }
    ++api.outstanding;
    watch.ready->store(false);
    api.deliver(watch,false);
    return wait;
}

DirectoryChanges::Wait DirectoryChanges::pending(Va handle,Va overlap) {
    std::lock_guard lock(impl_->mutex);
    if (overlap) {
        const auto i=impl_->watches.find(handle);
        if (i!=impl_->watches.end())
            for (const auto& r:i->second.requests)
                if (r->overlap==overlap) return impl_->wait_for(r,false);
    }
    return {};
}

void DirectoryChanges::cancel(Va handle,Va overlap,bool extended) {
    std::lock_guard lock(impl_->mutex);
    bool found=false;
    if (auto i=impl_->watches.find(handle);i!=impl_->watches.end()) {
        auto& watch=i->second;
        std::erase_if(watch.requests,[&](const auto& r) {
            if ((!extended && r->issuer!=std::this_thread::get_id()) ||
                (overlap && r->overlap!=overlap)) return false;
            impl_->finish(watch,*r,995);
            return found=true;
        });
    }
    if (!found && extended) throw FileError(1168,"directory request not found");
}

void DirectoryChanges::close(Va handle) {
    std::lock_guard lock(impl_->mutex);
    if (auto i=impl_->watches.find(handle);i!=impl_->watches.end()) {
        impl_->end(i->second,995);
        impl_->watches.erase(i);
    }
}

void DirectoryChanges::request_stop() { impl_->stop(); }

DirectoryChanges::Stats DirectoryChanges::statistics() const {
    std::lock_guard lock(impl_->mutex);
    return {impl_->watches.size(),impl_->outstanding,impl_->snapshots};
}

} // namespace transmute::win64
