// The memory of another process and the start of a suspended child, from the
// Microsoft Learn reference of ReadProcessMemory, WriteProcessMemory, the
// Virtual*Ex functions, GetThreadContext and SetThreadContext.
//
// Every guest process is a runner of its own, with its own address space. A
// child answers its parent's requests on a private socket (darwin::Link), and
// any process those of the others on a socket that it opens when one of them
// asks for it (its station). A child that was created suspended answers
// before it loads anything but its image.
#include "win64/abi/seh.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/handle_transfer.hpp"
#include "win64/runtime/nt_util.hpp"
#include "win64/runtime/peer.hpp"

#include <cstring>
#include <functional>
#include <list>
#include <fcntl.h>
#include <map>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace transmute::win64 {
namespace {

using namespace nt_service;
using Entry = CoreOps::Entry;
using Handler = CoreOps::Handler;
using Bytes = std::vector<std::uint8_t>;
using ChildPtr = std::shared_ptr<darwin::Child>;

enum class Op : std::uint8_t { Start = darwin::start_child, Describe, Read, Write, Service, Query, Take, Give, Thread, Threads };
constexpr std::size_t chunk = 1u << 20;
constexpr Dword partial_copy = 299, no_access = 998;
constexpr std::string_view starter = "RtlUserThreadStart";
// Parts of the PEB the loader fills in: Ldr, ProcessHeap, FastPebLock,
// TlsBitmap, LoaderLock, TlsExpansionBitmap and CSDVersion.
constexpr Va loader_cells[]{0x18,0x30,0x38,0x78,0x110,0x150,0x2e8,0x2f0};

struct Description { Va entry{}, peb{}, teb{}, stack{}; };

template <class T> void push(Bytes& out, const T& value) {
    const auto* from = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(),from,from+sizeof value);
}
void push(Bytes& out, std::string_view text) {
    push(out,Dword(text.size()));
    out.insert(out.end(),text.begin(),text.end());
}
// Reads fields in order; short data gives zeros.
struct Reader {
    std::span<const std::uint8_t> data;
    template <class T> T next() {
        T value{};
        if (data.size() < sizeof value) { data = {}; return value; }
        std::memcpy(&value,data.data(),sizeof value);
        data = data.subspan(sizeof value);
        return value;
    }
    std::string_view text() {
        const auto size = std::min<std::size_t>(next<Dword>(),data.size());
        const std::string_view out(reinterpret_cast<const char*>(data.data()),size);
        data = data.subspan(size);
        return out;
    }
};

// Memory of this process, as far as it can be accessed.
struct Copied { Va count{}; Dword error{}; };
Copied peek(Memory& m, Va from, Bytes& out, Va size) {
    out.resize(size);
    for (Va done = 0; done < size;) {
        const auto step = std::min<Va>(size-done,page_size-((from+done) & (page_size-1)));
        try { m.read(from+done,out.data()+done,step); }
        catch (const MemoryFault&) { out.resize(done); return {done,partial_copy}; }
        done += step;
    }
    return {size,0};
}
Copied poke(Memory& m, Va to, std::span<const std::uint8_t> data) {
    for (Va done = 0; done < data.size();) {
        const auto step = std::min<Va>(data.size()-done,page_size-((to+done) & (page_size-1)));
        try { m.write(to+done,data.data()+done,step); }
        catch (const MemoryFault&) { return {done,partial_copy}; }
        done += step;
    }
    return {data.size(),0};
}
struct Result { Va value{}; Dword error{}; };
Result call_memory(VirtualMemory& vm, Memory& m, std::string_view name, std::span<const Va> args) {
    Call call(m,args);
    const auto value = vm.dispatch(name,call).value_or(0);
    return {value,call.error()};
}
using Region = std::array<Va,6>; // MEMORY_BASIC_INFORMATION
std::optional<Region> region(VirtualMemory& vm, Memory& m, Va address, Va space) {
    const std::array<Va,3> args{address,space,sizeof(Region)};
    if (!call_memory(vm,m,"VirtualQuery",args).value) return std::nullopt;
    return m.read<Region>(space);
}
// WriteProcessMemory changes the protection of code for the copy, and it
// refuses data that the process itself could not write. The count stays
// untouched for a refusal.
Copied patch(VirtualMemory& vm, Memory& m, Va to, std::span<const std::uint8_t> data, Va space) {
    constexpr Dword writable = 0xcc, code = 0x30, committed = 0x1000;
    const auto info = region(vm,m,to,space);
    if (!info || Dword((*info)[4]) != committed) return {0,partial_copy};
    const auto protection = Dword((*info)[4] >> 32);
    if (protection & 0x100 || !(protection & (writable | code))) return {~Va{},no_access};
    if (protection & writable) return poke(m,to,data);
    const auto size = std::min<Va>(data.size(),(*info)[0]+(*info)[3]-to);
    const std::array<Va,4> open{to,size,0x40,space};
    if (const auto result = call_memory(vm,m,"VirtualProtect",open); !result.value) return {0,result.error};
    const auto done = poke(m,to,data.first(size));
    const std::array<Va,4> restore{to,size,m.read<Dword>(space),space};
    call_memory(vm,m,"VirtualProtect",restore);
    return size == data.size() ? done : Copied{done.count,partial_copy};
}

// What the parent has set up for a child that has not started.
struct Staged { std::weak_ptr<darwin::Child> child; std::optional<Cpu> context; };
struct Children {
    std::mutex mutex;
    std::map<const darwin::Child*,std::shared_ptr<Staged>> staged;
};

} // namespace

// ---- The child's side ----

struct Runtime::ParentServer {
    std::shared_ptr<darwin::Link> link;
    Description description; // of the first thread, before it runs
    std::thread thread;
    // Connections to the station.
    struct Visitor { std::shared_ptr<darwin::Link> link; std::thread thread; std::atomic_bool done{}; };
    int station{-1}, wake[2]{-1,-1};
    std::thread doorman;
    std::mutex mutex;
    std::list<std::shared_ptr<Visitor>> visitors;
    bool closing{};
    ~ParentServer() {
        if (link) link->close();
        if (thread.joinable()) thread.join();
        if (station >= 0) {
            {
                std::lock_guard lock(mutex);
                closing = true;
            }
            close(wake[1]);
            doorman.join();
            close(station);
            close(wake[0]);
        }
        for (const auto& visitor : visitors) {
            visitor->link->close();
            visitor->thread.join();
        }
    }
};

void Runtime::prepare_server() { parent_server_ = std::make_shared<ParentServer>(); }

void Runtime::serve(darwin::Link& link) {
    for (;;) {
        auto request = link.receive();
        if (request.data.empty() || !link.answer(answer(std::move(request)))) return;
    }
}

void Runtime::open_station() {
    auto& server = *parent_server_;
    if (server.station >= 0) return;
    if (server.wake[0] < 0) {
        if (pipe(server.wake)) return;
        for (const int end : server.wake) fcntl(end,F_SETFD,FD_CLOEXEC);
    }
    const int fd = shared_->open_station();
    if (fd < 0) return;
    server.station = fd;
    server.doorman = std::thread([this,&server,fd] {
        for (;;) {
            pollfd polls[]{{fd,POLLIN,0},{server.wake[0],POLLIN,0}};
            if (poll(polls,2,-1) < 0 && errno != EINTR) return;
            if (polls[1].revents) return;
            if (!polls[0].revents) continue;
            const int connection = accept(fd,nullptr,nullptr);
            if (connection < 0 && (errno == EINTR || errno == ECONNABORTED)) continue;
            if (connection < 0) return;
            uid_t user{};
            gid_t group{};
            const int quiet = 1;
            fcntl(connection,F_SETFD,FD_CLOEXEC);
            setsockopt(connection,SOL_SOCKET,SO_NOSIGPIPE,&quiet,sizeof quiet);
            const auto visitor = std::make_shared<ParentServer::Visitor>();
            visitor->link = std::make_shared<darwin::Link>(connection);
            if (getpeereid(connection,&user,&group) || user != geteuid()) continue;
            std::lock_guard lock(server.mutex);
            if (server.closing) return;
            for (auto it = server.visitors.begin(); it != server.visitors.end();) {
                if (!(*it)->done) { ++it; continue; }
                (*it)->thread.join();
                it = server.visitors.erase(it);
            }
            visitor->thread = std::thread([this,visitor] {
                serve(*visitor->link);
                visitor->done = true;
            });
            server.visitors.push_back(visitor);
        }
    });
}

std::optional<Cpu> Runtime::await_parent() {
    const auto link = darwin::parent_link();
    if (!link) return std::nullopt;
    std::optional<Cpu> context;
    parent_server_->link = link;
    parent_server_->description = {0,peb,main_.cpu.gs_base,main_.entry_context(0,{}).gpr[Rsp]};
    if (darwin::launched_suspended()) {
        premap_image();
        parent_server_->description.entry = premapped_->base+premapped_->image.entry_rva();
        std::array<Va,std::size(loader_cells)> cells{};
        for (std::size_t i = 0; i < cells.size(); ++i) {
            cells[i] = memory_.read<Va>(peb+loader_cells[i]);
            memory_.write<Va>(peb+loader_cells[i],0);
        }
        for (;;) {
            auto request = link->receive();
            // The parent is gone or gave the launch up: nothing has run.
            if (request.data.empty()) _exit(125);
            if (request.data[0] != std::uint8_t(Op::Start)) {
                if (!link->answer(answer(std::move(request)))) _exit(125);
                continue;
            }
            Reader order{std::span(request.data).subspan(1)};
            for (auto count = order.next<Dword>(); count; --count) {
                const auto address = order.next<Va>();
                const bool unavailable = order.next<std::uint8_t>();
                const auto library = order.text(), name = order.text();
                adopt_service(address,library,name,unavailable);
            }
            if (order.next<std::uint8_t>()) context = order.next<Cpu>();
            break;
        }
        for (std::size_t i = 0; i < cells.size(); ++i)
            if (!memory_.read<Va>(peb+loader_cells[i])) memory_.write(peb+loader_cells[i],cells[i]);
        // Data the parent placed on the stack must outlive the loader's calls.
        if (context) {
            const auto top = (context->gpr[Rsp]-0x200) & ~Va{15};
            if (top > main_.stack.guard+page_size && top < main_.cpu.gpr[Rsp]) main_.cpu.gpr[Rsp] = top;
        }
    }
    parent_server_->thread = std::thread([this,link] { serve(*link); });
    return context;
}

// Take, Give and Thread answer with an error code before anything else.
darwin::Link::Message Runtime::answer(darwin::Link::Message request) {
    Reader in{std::span(request.data).subspan(1)};
    const auto op = Op(request.data[0]);
    darwin::Link::Message out;
    if (op != Op::Take && op != Op::Give && op != Op::Thread && op != Op::Threads) {
        out.data = answer_memory(request.data);
        return out;
    }
    Dword failure = 5;
    try {
        push(out.data,Dword{0});
        switch (op) {
        case Op::Take: {
            const auto token = in.next<Va>();
            const bool closing = in.next<std::uint8_t>();
            const auto receiver = in.next<Dword>();
            auto handle = export_handle(token);
            if (handle.shared && receiver < darwin::Shared::process_count)
                process_.arena()->lend(handle.shared->first,handle.shared->second,receiver);
            push(out.data,std::uint8_t(handle.kind));
            push(out.data,handle.access);
            push(out.data,handle.flags);
            out.data.insert(out.data.end(),handle.data.begin(),handle.data.end());
            out.fds = std::move(handle.fds);
            if (closing) close_local(token);
            return out;
        }
        case Op::Give: {
            Transfer handle;
            handle.kind = Transfer::Kind(in.next<std::uint8_t>());
            const auto access = in.next<Dword>(), flags = in.next<Dword>();
            handle.data.assign(in.data.begin(),in.data.end());
            handle.fds = std::move(request.fds);
            push(out.data,import_handle(handle,access,flags));
            return out;
        }
        case Op::Thread: {
            const auto id = in.next<Dword>();
            const auto operation = ThreadApi::Remote(in.next<std::uint8_t>());
            const auto value = in.next<Dword>();
            Cpu cpu;
            if (operation == ThreadApi::Remote::Set) cpu = in.next<Cpu>();
            push(out.data,Dword(threads_.remote(id,operation,value,&cpu)));
            if (operation == ThreadApi::Remote::Get) push(out.data,cpu);
            return out;
        }
        case Op::Threads:
            for (const auto& thread : threads_.live_threads()) {
                push(out.data,Dword(thread.id));
                push(out.data,std::int32_t(thread.priority));
            }
            return out;
        default: break;
        }
    } catch (const FileError& e) { failure = e.code; }
    catch (const ThreadFailure& e) { failure = e.error; }
    catch (const std::exception&) {}
    out = {};
    push(out.data,failure ? failure : 5u);
    return out;
}

std::vector<std::uint8_t> Runtime::answer_memory(std::span<const std::uint8_t> request) {
    Reader in{request.subspan(1)};
    Bytes out;
    try {
        switch (Op(request[0])) {
        case Op::Describe: {
            push(out,parent_server_->description);
            return out;
        }
        case Op::Read: {
            const auto from = in.next<Va>(), size = std::min<Va>(in.next<Va>(),chunk);
            Bytes data;
            push(out,peek(memory_,from,data,size));
            out.insert(out.end(),data.begin(),data.end());
            return out;
        }
        case Op::Write: {
            const auto to = in.next<Va>();
            const bool patching = in.next<std::uint8_t>();
            const auto space = scratch(sizeof(Region));
            push(out,patching ? patch(vm_,memory_,to,in.data,space.address) : poke(memory_,to,in.data));
            return out;
        }
        case Op::Service: { // VirtualAlloc, VirtualFree, VirtualProtect
            const auto name = in.text();
            const auto space = scratch(16);
            std::vector<Va> args;
            while (!in.data.empty()) args.push_back(in.next<Va>());
            const bool protect = name == "VirtualProtect";
            if (protect) args.push_back(space.address);
            push(out,call_memory(vm_,memory_,name,args));
            push(out,protect ? memory_.read<Dword>(space.address) : 0u);
            return out;
        }
        case Op::Query: {
            const auto space = scratch(sizeof(Region));
            if (const auto info = region(vm_,memory_,in.next<Va>(),space.address)) push(out,*info);
            else out.push_back(0);
            return out;
        }
        default: break;
        }
    } catch (const std::exception&) {}
    return Bytes{0};
}

// ---- The parent's side ----

namespace peer {

Transfer take(darwin::Child& process, Va token, bool close) {
    Bytes request{std::uint8_t(Op::Take)};
    push(request,token);
    push(request,std::uint8_t(close));
    push(request,Dword(process.arena() ? process.arena()->self() : darwin::Shared::none));
    auto answer = process.exchange(request,{});
    Reader in{answer.data};
    if (const auto error = answer.data.empty() ? 5u : in.next<Dword>()) throw FileError(error,"handle of another process");
    Transfer handle;
    handle.kind = Transfer::Kind(in.next<std::uint8_t>());
    handle.access = in.next<Dword>();
    handle.flags = in.next<Dword>();
    handle.data.assign(in.data.begin(),in.data.end());
    handle.fds = std::move(answer.fds);
    return handle;
}

Va give(darwin::Child& process, const Transfer& handle, Dword access, Dword flags) {
    Bytes request{std::uint8_t(Op::Give),std::uint8_t(handle.kind)};
    push(request,access);
    push(request,flags);
    request.insert(request.end(),handle.data.begin(),handle.data.end());
    const auto answer = process.exchange(request,handle.fds.all());
    Reader in{answer.data};
    if (const auto error = answer.data.empty() ? 5u : in.next<Dword>()) throw FileError(error,"handle for another process");
    return in.next<Va>();
}

Dword thread(darwin::Child& process, Dword id, ThreadApi::Remote operation, Dword value, Cpu* cpu) {
    Bytes request{std::uint8_t(Op::Thread)};
    push(request,id);
    push(request,std::uint8_t(operation));
    push(request,value);
    if (operation == ThreadApi::Remote::Set) push(request,*cpu);
    const auto answer = process.exchange(request,{});
    Reader in{answer.data};
    if (const auto error = answer.data.empty() ? 5u : in.next<Dword>()) throw FileError(error,"thread of another process");
    const auto result = in.next<Dword>();
    if (operation == ThreadApi::Remote::Get) *cpu = in.next<Cpu>();
    return result;
}

std::vector<ThreadApi::ThreadInfo> threads(darwin::Child& process) {
    const auto answer = process.exchange(Bytes{std::uint8_t(Op::Threads)},{});
    Reader in{answer.data};
    std::vector<ThreadApi::ThreadInfo> result;
    if (answer.data.empty() || in.next<Dword>()) return result;
    while (!in.data.empty()) {
        const auto id = in.next<Dword>();
        result.push_back({id,in.next<std::int32_t>()});
    }
    return result;
}

} // namespace peer

std::span<const CoreOps::Entry> CoreOps::child_control() {
    // The child behind a handle with this access; null for this process.
    // Throws FileError for other handles.
    static constexpr auto target = [](Context& x, Va handle, Dword access) -> ChildPtr {
        if (handle == process_self) return nullptr;
        const auto remote = x.r.process_.remote(handle);
        if (!remote) {
            // Handles of other tables: only this process can own them.
            const auto id = handle ? Dword(invoke(x,K,"GetProcessId",{handle})) : 0;
            if (id != Dword(invoke(x,K,"GetCurrentProcessId",{}))) throw FileError(6,"not a process");
            return nullptr;
        }
        if (remote->thread) throw FileError(6,"not a process");
        if ((remote->access & access) != access) throw FileError(5,"missing process access");
        return remote->child;
    };
    static constexpr auto staged = [](Context& x, const ChildPtr& child) -> std::shared_ptr<Staged> {
        auto& all = state<Children>(x,"child_control");
        std::lock_guard lock(all.mutex);
        std::erase_if(all.staged,[](const auto& item) { return item.second->child.expired(); });
        auto& slot = all.staged[child.get()];
        if (slot) return slot;
        slot = std::make_shared<Staged>();
        slot->child = child;
        // Programs pass addresses of system functions to the child, where
        // Windows has the same libraries at the same place.
        child->start_with([&r = x.r,item = slot] {
            Bytes out{std::uint8_t(Op::Start)};
            const auto count = out.size();
            Dword services = 0;
            push(out,services);
            {
                std::shared_lock lock(r.addresses_mutex_);
                for (const auto& [address,entry] : r.services_) {
                    if (address >= service_base+Runtime::second_address) break;
                    push(out,address);
                    push(out,std::uint8_t(entry.unavailable));
                    push(out,std::string_view(entry.library));
                    push(out,std::string_view(entry.name));
                    ++services;
                }
            }
            std::memcpy(out.data()+count,&services,sizeof services);
            push(out,std::uint8_t(item->context.has_value()));
            if (item->context) push(out,*item->context);
            return out;
        });
        return slot;
    };
    static constexpr auto ask = [](Context& x, const ChildPtr& child, Op op, const Bytes& body) -> Bytes {
        if (!child->foreign()) (void)staged(x,child);
        Bytes request{std::uint8_t(op)};
        request.insert(request.end(),body.begin(),body.end());
        return child->request(request);
    };
    static constexpr auto guarded = [](Context& x, auto body) -> Va {
        try { return body(); }
        catch (const FileError& e) { return x.fail(e.code); }
        catch (const MemoryFault&) { return x.fail(no_access); }
    };

    static constexpr auto read = [](Context& x) -> Copied {
        // (process, source, destination, size, count*)
        const auto child = target(x,x.arg(0),0x10);
        const auto from = x.arg(1), to = x.arg(2), size = x.arg(3);
        Copied total;
        while (total.count < size && !total.error) {
            const auto step = std::min<Va>(size-total.count,chunk);
            Bytes data;
            Copied got;
            if (child) {
                Bytes body;
                push(body,from+total.count);
                push(body,step);
                data = ask(x,child,Op::Read,body);
                if (data.size() < sizeof got) { total.error = 5; break; }
                std::memcpy(&got,data.data(),sizeof got);
                data.erase(data.begin(),data.begin()+sizeof got);
            } else got = peek(x.m,from+total.count,data,step);
            const auto stored = poke(x.m,to+total.count,data);
            total.count += stored.count;
            total.error = got.error ? got.error : stored.error;
        }
        return total;
    };
    static constexpr auto write = [](Context& x, bool patching) -> Copied {
        const auto child = target(x,x.arg(0),0x28);
        const auto to = x.arg(1), from = x.arg(2), size = x.arg(3);
        // The whole source has to be readable before anything is written.
        Bytes data;
        if (size > (1ull << 32)) return {0,8};
        if (const auto source = peek(x.m,from,data,size); source.error) return {0,source.error};
        const auto space = scratch(x,sizeof(Region));
        Copied total;
        while (total.count < size && !total.error) {
            const auto part = std::span<const std::uint8_t>(data).subspan(total.count,std::min<Va>(size-total.count,chunk));
            Copied got;
            if (child) {
                Bytes body;
                push(body,to+total.count);
                push(body,std::uint8_t(patching));
                body.insert(body.end(),part.begin(),part.end());
                const auto answer = ask(x,child,Op::Write,body);
                if (answer.size() != sizeof got) { total.error = 5; break; }
                std::memcpy(&got,answer.data(),sizeof got);
            } else got = patching ? patch(x.r.vm_,x.m,to+total.count,part,space.address) : poke(x.m,to+total.count,part);
            total.error = got.error;
            if (got.count == ~Va{}) { if (!total.count) total.count = got.count; break; }
            total.count += got.count;
        }
        return total;
    };
    static constexpr auto finish = [](Context& x, const Copied& done) -> Va {
        if (x.arg(4) && done.count != ~Va{}) x.m.write<Va>(x.arg(4),done.count);
        return done.error ? x.fail(done.error) : 1;
    };
    static constexpr auto native_copy = [](Context& x, auto body) -> Va {
        return native(x,[&]() -> Va {
            const auto done = body();
            put(x,x.arg(4),done.count);
            if (done.error) throw Status{done.error == partial_copy ? 0x8000000d : status_of(done.error)};
            return 0;
        });
    };
    // A Virtual*Ex function: this process or its child runs the plain one.
    static constexpr auto memory_service = [](Context& x, const ChildPtr& child, std::string_view name,
                                              std::initializer_list<Va> args, Va old = 0) -> Va {
        if (!child) {
            std::vector<Va> all(args);
            if (name == "VirtualProtect") all.push_back(old);
            Call call(x.m,all);
            const auto value = x.r.vm_.dispatch(name,call).value_or(0);
            return value ? value : x.fail(call.error());
        }
        if (name == "VirtualProtect") x.m.check_write(old,4);
        Bytes body;
        push(body,name);
        for (const auto value : args) push(body,value);
        const auto answer = ask(x,child,Op::Service,body);
        if (answer.size() < sizeof(Result)+4) return x.fail(5);
        Reader in{answer};
        const auto result = in.next<Result>();
        if (!result.value) return x.fail(result.error);
        if (name == "VirtualProtect") x.m.write(old,in.next<Dword>());
        return result.value;
    };
    // The process of another process's thread, or null when the handle
    // belongs to this one.
    static constexpr auto first_thread = [](Context& x, Va handle, Dword access) -> ChildPtr {
        const auto remote = x.r.process_.remote(handle);
        if (!remote || !remote->child) return nullptr;
        if (!remote->thread) throw FileError(6,"not a thread");
        if ((remote->access & access) != access) throw FileError(5,"missing thread access");
        return remote->child;
    };
    static constexpr auto describe_child = [](Context& x, const ChildPtr& child) -> Description {
        const auto answer = ask(x,child,Op::Describe,{});
        if (answer.size() != sizeof(Description)) throw FileError(5,"child has exited");
        return Reader{answer}.next<Description>();
    };
    static constexpr auto context = [](Context& x, bool set) -> Va {
        namespace flag = context_flag;
        const auto child = first_thread(x,x.arg(0),set ? 0x10 : 0x08);
        if (!child) return x.r.threads_.dispatch(x.name,x.c).value_or(0);
        const auto address = x.arg(1);
        if (!address || (address & 15)) return x.fail(no_access);
        std::array<std::uint8_t,context_size> image;
        x.m.read(address,image.data(),image.size());
        const auto flags = x.m.read<Dword>(address+0x30);
        if (!(flags & flag::amd64) || (flags & ~(flag::amd64 | flag::groups | flag::xstate | flag::ignored)))
            return x.fail(87);
        if (child->started()) {
            const auto id = x.r.process_.remote(x.arg(0))->tid;
            Cpu cpu;
            peer::thread(*child,id,ThreadApi::Remote::Get,0,&cpu);
            if (!set) {
                capture_context(cpu,flags,image);
                x.m.write(address,image.data(),image.size());
                if (flags & flag::xstate) capture_xstate(x.m,address,cpu);
                return 1;
            }
            install_context(cpu,flags,image);
            if (flags & flag::xstate) install_xstate(x.m,address,cpu);
            peer::thread(*child,id,ThreadApi::Remote::Set,0,&cpu);
            return 1;
        }
        const auto item = staged(x,child);
        auto cpu = item->context.value_or(Cpu{});
        if (!item->context) {
            const auto start = describe_child(x,child);
            cpu.rip = x.r.resolve(x.t,x.r.load(x.t,T,true),starter,0,true);
            cpu.gpr[Rcx] = start.entry;
            cpu.gpr[Rdx] = start.peb;
            cpu.gpr[Rsp] = start.stack;
            cpu.gs_base = start.teb;
            cpu.rflags = 0x200;
            cpu.x87.control = 0x27f;
        }
        if (!set) {
            capture_context(cpu,flags,image);
            x.m.write(address,image.data(),image.size());
            if (flags & flag::xstate) capture_xstate(x.m,address,cpu);
            return 1;
        }
        install_context(cpu,flags,image);
        if (flags & flag::xstate) install_xstate(x.m,address,cpu);
        item->context = cpu;
        return 1;
    };

    static constexpr Entry entries[]{
        {K,"ReadProcessMemory",[](Context& x) { return guarded(x,[&] { put<Va>(x,x.arg(4),0); return finish(x,read(x)); }); }},
        {K,"WriteProcessMemory",[](Context& x) { return guarded(x,[&] { put<Va>(x,x.arg(4),0); return finish(x,write(x,true)); }); }},
        {T,"NtReadVirtualMemory",[](Context& x) { return native_copy(x,[&] { return read(x); }); }},
        {T,"NtWriteVirtualMemory",[](Context& x) { return native_copy(x,[&] { return write(x,false); }); }},
        {K,"VirtualAllocEx",[](Context& x) { return guarded(x,[&]() -> Va {
            return memory_service(x,target(x,x.arg(0),8),"VirtualAlloc",{x.arg(1),x.arg(2),x.arg(3),x.arg(4)});
        }); }},
        {K,"VirtualAllocExNuma",[](Context& x) { return guarded(x,[&]() -> Va {
            // The single node 0 holds all memory. NUMA_NO_PREFERRED_NODE is ~0.
            if (x.arg32(5) && x.arg32(5) != ~Dword{}) return x.fail(87);
            return memory_service(x,target(x,x.arg(0),8),"VirtualAlloc",{x.arg(1),x.arg(2),x.arg(3),x.arg(4)});
        }); }},
        {K,"VirtualFreeEx",[](Context& x) { return guarded(x,[&]() -> Va {
            return memory_service(x,target(x,x.arg(0),8),"VirtualFree",{x.arg(1),x.arg(2),x.arg(3)});
        }); }},
        {K,"VirtualProtectEx",[](Context& x) { return guarded(x,[&]() -> Va {
            return memory_service(x,target(x,x.arg(0),8),"VirtualProtect",{x.arg(1),x.arg(2),x.arg(3)},x.arg(4));
        }); }},
        {K,"VirtualQueryEx",[](Context& x) { return guarded(x,[&]() -> Va {
            const auto child = target(x,x.arg(0),0x400);
            if (!child) {
                const std::array<Va,3> args{x.arg(1),x.arg(2),x.arg(3)};
                const auto result = call_memory(x.r.vm_,x.m,"VirtualQuery",args);
                return result.value ? result.value : x.fail(result.error);
            }
            if (x.arg(3) < sizeof(Region)) return x.fail(24);
            Bytes body;
            push(body,x.arg(1));
            const auto answer = ask(x,child,Op::Query,body);
            if (answer.size() != sizeof(Region)) return x.fail(answer.empty() ? 5 : 87);
            x.m.write(x.arg(2),answer.data(),answer.size());
            return sizeof(Region);
        }); }},
        {K,"GetThreadContext",[](Context& x) { return guarded(x,[&] { return context(x,false); }); }},
        {K,"SetThreadContext",[](Context& x) { return guarded(x,[&] { return context(x,true); }); }},
        {T,"NtQueryInformationThread",[](Context& x) -> Va {
            const auto remote = x.r.process_.remote(x.arg(0));
            if (!remote || !remote->thread || !remote->child) return x.r.nt_thread_api(x.name,x.c,x.t).value_or(0);
            return native(x,[&]() -> Va { // (thread, class, buffer, length, returned*)
                if (x.arg32(1)) throw Status{invalid_class};
                if (x.arg32(3) != 48) throw Status{length_mismatch};
                const auto& child = remote->child;
                // THREAD_BASIC_INFORMATION: status, TEB, process and thread,
                // affinity and priorities.
                const bool first = remote->tid == child->id()+1;
                const auto teb = [&]() -> Va {
                    if (child->exit_code()) return 0;
                    if (first) return describe_child(x,child).teb;
                    Cpu cpu;
                    try { peer::thread(*child,remote->tid,ThreadApi::Remote::Get,0,&cpu); }
                    catch (const FileError&) { return 0; } // only a suspended thread shows it
                    return cpu.gs_base;
                }();
                const std::array<Va,6> info{first ? child->exit_code(true).value_or(259) : child->exit_code().value_or(259),
                    teb,child->id(),remote->tid,0xff,8 | 8ull << 32};
                x.m.write(x.arg(2),info);
                put(x,x.arg(4),Dword(sizeof info));
                return 0;
            });
        }},
        // Where a new thread begins: it calls its function and exits.
        {T,starter,[](Context& x) -> Va {
            const auto code = x.c.callback(x.arg(0),std::array<Va,1>{x.arg(1)});
            return x.t.exited ? code : invoke(x,K,"ExitThread",{Dword(code)});
        }},
    };
    return entries;
}

} // namespace transmute::win64
