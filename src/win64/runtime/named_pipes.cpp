#include "win64/runtime/named_pipes.hpp"

#include "win64/abi/call.hpp"
#include "win64/host/darwin/pipe_directory.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/handle_transfer.hpp"
#include "win64/runtime/object_names.hpp"
#include "win64/runtime/completion.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/nt_open.hpp"
#include "win64/runtime/process.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <list>
#include <map>
#include <mutex>
#include <thread>

namespace transmute::win64 {
namespace {
using darwin::Pipe;
using Word = std::uint32_t;
constexpr Word connected = 535, listening = 536, aborted = 995, incomplete = 996, pending = 997;
constexpr Word more_data = 234, bad_pipe = 230, status_overflow = 0x80000005;
constexpr Word status_pending = 0x103, status_cancelled = 0xc0000120, status_broken = 0xc000014b;
constexpr Word not_connected = 233, status_disconnected = 0xc00000b0, closing = 232, status_closing = 0xc00000b1;
constexpr Word read_access = 0x120089, write_access = 0x120116;
constexpr Word flag_overlapped = 0x40000000, first_instance = 0x80000;
constexpr std::string_view operations[]{
    "CreateNamedPipeA","CreateNamedPipeW","ConnectNamedPipe","DisconnectNamedPipe",
    "WaitNamedPipeA","WaitNamedPipeW","CreateFileA","CreateFileW","CancelIoEx","CancelIo",
    "CreateIoCompletionPort","GetOverlappedResult","SetFileCompletionNotificationModes",
    "FlushFileBuffers","TransactNamedPipe","CallNamedPipeA","CallNamedPipeW","GetNamedPipeClientProcessId","GetNamedPipeServerProcessId","GetNamedPipeInfo",
    "NtCreateNamedPipeFile","ZwCreateNamedPipeFile","NtSetInformationFile"
};
} // namespace

namespace {
struct Endpoint {
    std::u16string name;
    Pipe::Ptr io;
    Pipe::Ptr waiting;
    bool server{}, closed{};
    // The state of the file object, for those who wait on the pipe itself:
    // set while no request runs that has no event of its own.
    std::shared_ptr<std::atomic<bool>> signaled = std::make_shared<std::atomic<bool>>(true);
    bool disconnected{}; // a server between DisconnectNamedPipe and ConnectNamedPipe
    Word direction{}, max_instances{}, timeout{}, inbound{}, outbound{}, mode{};
    std::uint64_t order{}; // of listening
    Word peer{}; // process at the other end, once connected
    // A message pipe sends each write as its length and its bytes. Only a
    // whole message may follow another, so one request writes at a time.
    bool message{}, whole{}; // PIPE_TYPE_MESSAGE, PIPE_READMODE_MESSAGE
    Word unread{};           // rest of the message being read
    const void* writer{};    // the request in the middle of a message
    // Of a listening instance that several processes hold: a count of one
    // for the process that gives the waiting end away, and then the client.
    // `pulses` counts the handles that are on their way to a new process.
    std::shared_ptr<darwin::Shared::Share> ticket;
    bool dropped() const { return io && io->dropped(); } // the server disconnected
    // What this end may have written before its writes wait for the reader.
    // A pipe made without a size gets what the host gives.
    std::uint64_t quota() const {
        const auto size = server ? outbound : inbound;
        return size ? size : UINT64_MAX/2;
    }
    std::uint64_t room() const {
        const auto sent = io->payload_sent(), taken = io->payload_taken();
        const auto used = sent > taken ? sent-taken : 0;
        return used < quota() ? quota()-used : 0;
    }
    bool listening() {
        if (waiting && ticket) {
            darwin::Shared::Hold hold(ticket->arena());
            const auto& state = ticket->object().sync;
            if (!state.count) {
                waiting.reset();
                peer = state.owner_thread;
            }
        }
        return bool(waiting);
    }
    Pipe::Ptr give(Word client) {
        if (!listening()) return nullptr;
        if (ticket) {
            darwin::Shared::Hold hold(ticket->arena());
            auto& state = ticket->object().sync;
            if (!std::exchange(state.count,0)) { waiting.reset(); return nullptr; }
            state.owner_thread = client;
            hold.ring(ticket->object().holders);
        }
        peer = client;
        return std::exchange(waiting,nullptr);
    }
    // Another process will have this instance as soon as it runs.
    bool travels() const {
        darwin::Shared::Hold hold(ticket->arena());
        const auto& object = ticket->object();
        if (!object.sync.pulses) return false;
        for (unsigned i = 0; i < darwin::Shared::process_count; ++i) {
            if (i == ticket->arena().self() || !darwin::Shared::test(object.holders,i)) continue;
            const auto life = ticket->arena().process(i).life;
            if (life == darwin::Shared::Life::starting || life == darwin::Shared::Life::running) return true;
        }
        return false;
    }
    CompletionPorts::Binding completion;
};
using End = std::shared_ptr<Endpoint>;
struct Handle {
    End end;
    Word flags, access;
    // On the server, bit 4 is FILE_CREATE_PIPE_INSTANCE, not write access.
    bool writable() const { return (access & (end->server ? 2u : 6u)) != 0; }
};

struct PipeOpen {
    bool server{}, nowait{};
    Word access{}, flags{}, mode{}, direction{}, disposition{}, count{}, timeout{}, inbound{}, outbound{};
    bool message{}, whole{};
};

void check(Memory& memory, Va address, Va size, unsigned rights = Write) {
    if (!size) return;
    if (!address || size > UINT64_MAX - address) throw FileError(998,"invalid pipe buffer");
    const auto last = address + size;
    for (Va p = address; p < last; p += page_size - (p & (page_size-1)))
        if ((memory.rights(p) & (rights | Guard)) != rights) throw FileError(998,"pipe buffer protection");
}

Word attributes(Call& c,unsigned index) {
    const auto address = c.arg(index);
    if (!address) return 0;
    check(c.memory,address,24,Read);
    if (c.memory.read<Word>(address) < 24) throw FileError(87,"pipe SECURITY_ATTRIBUTES");
    // Every guest object belongs to the one guest account, so a supplied
    // descriptor only has to be well formed; it grants nothing further.
    if (const auto descriptor = c.memory.read<Va>(address+8);
        descriptor && c.memory.read<std::uint8_t>(descriptor) != 1)
        throw FileError(1338,"invalid pipe security descriptor");
    return c.memory.read<Word>(address+16) ? 1 : 0;
}

Word status(Word error) {
    if (!error) return 0;
    if (error == aborted) return status_cancelled;
    if (error == 109) return status_broken;
    if (error == more_data) return status_overflow;
    if (error == not_connected) return status_disconnected;
    if (error == closing) return status_closing;
    return 0xc0000005;
}
Word error(Word code) {
    if (code == status_cancelled) return aborted;
    if (code == status_broken) return 109;
    if (code == status_overflow) return more_data;
    if (code == status_disconnected) return not_connected;
    if (code == status_closing) return closing;
    if (code == 0xc0000005) return 998;
    return 31;
}

constexpr Word generic(Word access) {
    if (access & 0x90000000) access |= read_access;
    if (access & 0x50000000) access |= write_access;
    return access & 0x0fffffff;
}

enum class Kind { Connect, Read, Write };

struct Request {
    End end;
    Memory* memory;
    Kind kind;
    Va handle, overlap, buffer;
    Word length, done{};
    std::optional<std::uint64_t> mark{}; // a write that is all in the pipe: where it ends
    std::thread::id thread{std::this_thread::get_id()};
    bool notify{};
    bool eager{}; // half of a transaction, which does not wait for room
    // A read that began before the server disconnected. What the server had
    // written by then went straight to it.
    bool early{};
    std::function<void()> signal{};
    std::function<void(unsigned,unsigned)> routine{};
};

} // namespace

struct NamedPipes::Impl {
    using Lock = std::unique_lock<std::mutex>;
    CompletionPorts* ports;
    std::function<std::function<void()>(Va)> event_source;
    std::map<Va,Handle> handles;
    Va next{first};
    // Listening instances whose last handle here is closed, while the child
    // that inherited them starts. Their names must not vanish in between.
    std::vector<End> lent;
    std::mutex mutex;
    std::condition_variable changed;
    std::list<Request> requests;
    std::thread worker;
    bool stopping{};
    std::map<unsigned,bool> waits; // threads in a synchronous request, and whether it was cancelled

    // A synchronous request of the calling thread.
    struct Wait {
        Impl& owner;
        unsigned thread;
        Wait(Impl& impl, Call& c) : owner(impl), thread(c.thread_id()) { owner.waits[thread] = false; }
        Wait(const Wait&) = delete;
        ~Wait() { owner.waits.erase(thread); }
        void pause(Lock& lock) {
            owner.changed.wait_for(lock,std::chrono::milliseconds(1));
            if (owner.waits[thread]) throw FileError(aborted,"cancelled by another thread");
        }
    };

    std::shared_ptr<darwin::Shared> arena;
    darwin::PipeDirectory directory; // answers under `mutex`: never call it with the lock held

    Impl(CompletionPorts* ports, Files& files)
        : ports(ports), directory(files,[this](const auto& request) { return answer(request); }) {}

    // A listening instance for another process.
    darwin::PipeDirectory::Offer answer(const darwin::PipeDirectory::Request& request) {
        Lock lock(mutex);
        const auto instances = servers(request.name);
        if (stopping || instances.empty()) return {};
        const auto& first = *instances.front();
        darwin::PipeDirectory::Offer offer{231,first.direction,first.max_instances,first.inbound,first.outbound,
                                           first.timeout,ProcessApi::current_id(),first.message,{}};
        for (const auto& server : instances) {
            if (!server->listening()) continue;
            offer.error = 0;
            if (request.kind != darwin::PipeDirectory::open) break;
            offer.error = denied(*server,request.access);
            if (offer.error) break;
            offer.end = server->give(request.process);
            if (!offer.end) { offer.error = 231; continue; }
            changed.notify_all();
            break;
        }
        return offer;
    }

    static Word denied(const Endpoint& server, Word access) {
        return ((access & 1) && !(server.direction & 2)) || ((access & 6) && !(server.direction & 1)) ? 5 : 0;
    }

    // Open a pipe that another process serves; throws when there is none.
    Va attach_remote(Lock& lock, const std::u16string& key, const PipeOpen& options,
                     const std::function<void(Va,Word)>& publish = {}) {
        lock.unlock();
        auto offer = directory.ask({key,darwin::PipeDirectory::open,options.access,ProcessApi::current_id()});
        lock.lock();
        if (offer.error) throw FileError(offer.error,"pipe of another process");
        if (stopping || !offer.end) throw FileError(aborted,"process terminating");
        const auto end = std::make_shared<Endpoint>();
        end->name = key;
        end->mode = options.mode;
        end->completion.overlapped = !(options.mode & 0x30);
        end->direction = offer.direction;
        end->message = offer.message != 0;
        end->max_instances = offer.instances;
        end->inbound = offer.inbound;
        end->outbound = offer.outbound;
        end->peer = offer.process;
        end->io = std::move(offer.end);
        const auto token = add({end,options.flags,options.access});
        try { if (publish) publish(token,1); }
        catch (...) { handles.erase(token); throw; }
        return token;
    }

    Handle& get(Va token) {
        const auto it = handles.find(token);
        if (it == handles.end()) throw FileError(6,"stale named pipe handle");
        return it->second;
    }

    Va add(Handle handle, Va exact = 0) {
        if (exact) {
            if (!owns(exact) || !handles.try_emplace(exact,handle).second) throw FileError(6,"handle value in use");
            return exact;
        }
        if (handles.size() >= limit-first) throw FileError(4,"named pipe handle table full");
        do {
            const auto token = next++;
            if (next == limit) next = first;
            if (handles.try_emplace(token,handle).second) return token;
        } while (true);
    }

    std::vector<End> servers(const std::u16string& key) {
        std::vector<End> result;
        for (auto& [token,h] : handles)
            if (h.end->server && h.end->name == key && std::ranges::find(result,h.end) == result.end())
                result.push_back(h.end);
        std::erase_if(lent,[](const End& end) { return !end->listening() || !end->travels(); });
        for (const auto& end : lent) if (end->name == key) result.push_back(end);
        // A client gets the instance that has listened for longest.
        std::ranges::sort(result,{},&Endpoint::order);
        return result;
    }

    static void listen(Endpoint& end) {
        auto pair = Pipe::duplex(end.inbound,end.outbound);
        end.io = std::move(pair[0]);
        end.waiting = std::move(pair[1]);
        end.ticket.reset();
        end.disconnected = false;
        static std::atomic<std::uint64_t> count;
        end.order = ++count;
    }

    Va attach(const std::u16string& key, const PipeOpen& options,
              const std::function<void(Va,Word)>& publish = {}) {
        const auto instances = servers(key);
        const auto end = std::make_shared<Endpoint>();
        end->name = key;
        end->server = options.server;
        end->mode = options.mode;
        end->completion.overlapped = !(options.mode & 0x30);
        End selected;
        if (options.server) {
            if (instances.empty() && options.disposition == 1) throw FileError(2,"pipe not found");
            if (!instances.empty()) {
                const auto& original = *instances.front();
                if (options.disposition == 2) throw FileError(5,"pipe already exists");
                if (original.direction != options.direction)
                    throw FileError(5,"inconsistent pipe configuration");
                if (instances.size() >= original.max_instances) throw FileError(231,"pipe instance limit");
            }
            end->max_instances = instances.empty() ? options.count : instances.front()->max_instances;
            end->timeout = options.timeout;
            end->direction = options.direction;
            end->message = options.message;
            end->whole = options.whole;
            end->inbound = options.inbound;
            end->outbound = options.outbound;
            listen(*end);
            end->io->nowait(options.nowait);
        } else {
            if (instances.empty()) throw FileError(2,"pipe not found");
            for (const auto& server : instances) if (server->listening()) {
                selected = server;
                break;
            }
            if (!selected) throw FileError(231,"all pipe instances busy");
            if (denied(*selected,options.access)) throw FileError(5,"wrong pipe access");
            end->peer = ProcessApi::current_id();
            end->direction = selected->direction;
            end->message = selected->message;
            end->max_instances = selected->max_instances;
            end->inbound = selected->inbound;
            end->outbound = selected->outbound;
            end->io = selected->waiting;
        }
        // A fault publishing an NT handle must leave the listening endpoint
        // available, including any previously queued ConnectNamedPipe request.
        const auto token = add({end,options.flags,options.access});
        try { if (publish) publish(token,instances.empty() ? 2 : 1); }
        catch (...) { handles.erase(token); throw; }
        if (selected && !selected->give(ProcessApi::current_id())) {
            handles.erase(token);
            throw FileError(231,"all pipe instances busy");
        }
        if (selected) drive();
        changed.notify_all();
        return token;
    }

    std::optional<Va> native_open(Lock& lock, std::string_view name, Call& c) {
        constexpr Word invalid = 0xc000000d, fault = 0xc0000005, unsupported = 0xc00000bb;
        constexpr Word denied = 0xc0000022, bad_name = 0xc0000033, bad_path = 0xc000003a;
        const bool server = name.ends_with("CreateNamedPipeFile");
        const bool create = name.ends_with("CreateFile");
        const auto output = c.arg(0), io = c.arg(3);
        auto failure = [&](Word status) -> Va {
            try { c.memory.write(io,std::array<Va,2>{status,0}); }
            catch (const MemoryFault&) { return fault; }
            return status;
        };
        try {
            c.memory.check_write(output,sizeof(Va));
            c.memory.check_write(io,16);
        } catch (const MemoryFault&) { return fault; }
        try {
            if (output < io+16 && io < output+8) return failure(invalid);
            const auto object = nt_object_name(c.memory,c.arg(2));
            if (object.root) {
                if (!server) return std::nullopt;
                return failure(unsupported);
            }
            const auto folded = fold_case(object.path);
            constexpr std::u16string_view prefixes[]{
                u"\\device\\namedpipe\\",u"\\??\\pipe\\",u"\\dosdevices\\pipe\\"
            };
            std::u16string_view tail;
            for (const auto prefix : prefixes) if (folded.starts_with(prefix)) {
                tail=std::u16string_view(folded).substr(prefix.size());
                break;
            }
            if (!tail.data()) {
                if (!server) return std::nullopt; // disk or another device
                return failure(bad_path);
            }
            if (tail.empty() || tail.back()==u'\\' || tail.size()>247 || tail.find_first_of(u"/:")!=tail.npos)
                return failure(bad_name);
            for (auto rest=tail;!rest.empty();) {
                const auto next=rest.find(u'\\');
                const auto item=rest.substr(0,next);
                if (item.empty() || item==u"." || item==u"..") return failure(bad_name);
                if (next==rest.npos) break;
                rest.remove_prefix(next+1);
            }
            std::u16string key=uR"(\\.\pipe\)";
            key.append(tail);
            PipeOpen options{};
            options.server = server;
            options.access = generic(Word(c.arg(1)));
            options.flags = object.inherit;
            const auto share = Word(c.arg(create ? 6 : 4));
            const auto flags = Word(c.arg(server ? 6 : create ? 8 : 5));
            if (share>7 || (flags & 0x30)==0x30 || ((flags & 0x30) && !(options.access & 0x100000)))
                return failure(invalid);
            if (flags & ~0x72u) return failure(unsupported);
            options.mode = flags & 0x32;
            if (server) {
                const auto type=Word(c.arg(7)), read_mode=Word(c.arg(8)), completion=Word(c.arg(9));
                options.disposition=Word(c.arg(5));
                options.count=Word(c.arg(10));
                if (!share || share>3 || !options.count || type>3 || read_mode>1 || completion>1 ||
                    options.disposition<1 || options.disposition>3 || (read_mode && !(type & 1)))
                    return failure(invalid);
                options.message = type & 1;
                options.whole = read_mode;
                options.nowait = completion;
                options.inbound = Word(c.arg(11));
                options.outbound = Word(c.arg(12));
                options.timeout = 50;
                if (const auto address=c.arg(13)) {
                    const auto time=c.memory.read<std::int64_t>(address);
                    if (time>0) return failure(invalid);
                    const auto ms=(Va{0}-Va(time)+9999)/10000;
                    if (ms) options.timeout=Word(std::min<Va>(ms,UINT32_MAX-1));
                }
                // The native share mask specifies the direction offered to
                // the client, the inverse of the server's data rights.
                options.direction = ((share & 1)<<1) | ((share & 2)>>1);
                if ((options.access & 3) & ~options.direction) return failure(denied);
            } else if (create) {
                const auto disposition = Word(c.arg(7));
                if (disposition!=1 && disposition!=3) return failure(invalid);
                if (Word(c.arg(10)) || (c.arg(4) && c.memory.read<Va>(c.arg(4)))) return failure(unsupported);
            }
            if (stopping) return failure(status_cancelled);
            const auto publish = [&](Va token,Word information) {
                c.memory.write(io,std::array<Va,2>{0,information});
                c.memory.write(output,token);
            };
            if (server) publish_name(lock,key,options.disposition == 2);
            if (!server && servers(key).empty()) attach_remote(lock,key,options,publish);
            else attach(key,options,publish);
            return 0;
        } catch (const NtObjectError& e) { return failure(e.code); }
          catch (const MemoryFault&) { return failure(fault); }
          catch (const std::bad_alloc&) { return failure(0xc0000017); }
          catch (const FileError& e) {
              switch (e.code) {
              case 2: return failure(0xc0000034);
              case 4: return failure(0xc000011f);
              case 5: return failure(denied);
              case 8: return failure(0xc0000017);
              case 231: return failure(server ? 0xc00000ab : 0xc00000ac);
              default: return failure(invalid);
              }
          }
    }

    // Make this process's pipes reachable, before it creates an instance.
    void publish_name(Lock& lock, const std::u16string& key, bool exclusive) {
        lock.unlock();
        struct Relock { Lock& lock; ~Relock() { lock.lock(); } } relock{lock};
        directory.serve();
        if (exclusive && directory.ask({key,darwin::PipeDirectory::probe,0,ProcessApi::current_id()}).error != 2)
            throw FileError(5,"pipe exists in another process");
    }

    // WaitNamedPipe for a pipe of another process.
    Va wait_remote(Lock& lock, const std::u16string& key, Word timeout) {
        const auto start = std::chrono::steady_clock::now();
        for (;;) {
            lock.unlock();
            const auto offer = directory.ask({key,darwin::PipeDirectory::probe,0,ProcessApi::current_id()});
            lock.lock();
            if (stopping) throw FileError(aborted,"process terminating");
            if (offer.error == 2) throw FileError(2,"pipe not found");
            if (!offer.error) return 1;
            const std::chrono::milliseconds limit(timeout ? timeout : offer.timeout);
            if (timeout != UINT32_MAX && std::chrono::steady_clock::now()-start >= limit)
                throw FileError(121,"pipe unavailable");
            changed.wait_for(lock,std::chrono::milliseconds(5));
        }
    }

    // (name, request, bytes, reply, bytes, count*, timeout): open, one
    // transaction and close.
    Va call_pipe(Lock& lock, const std::u16string& key, Call& c) {
        constexpr Word nowait = 1;
        const auto timeout = Word(c.arg(6));
        PipeOpen options{};
        options.access = read_access | write_access;
        options.mode = 0x20;
        const auto start = std::chrono::steady_clock::now();
        Va token{};
        while (!token) {
            try { token = servers(key).empty() ? attach_remote(lock,key,options) : attach(key,options); }
            catch (const FileError& e) {
                if (e.code != 231 || timeout == nowait) throw;
                const auto instances = servers(key);
                const std::chrono::milliseconds limit(timeout ? timeout : instances.empty() ? 50 : instances.front()->timeout);
                if (timeout != UINT32_MAX && std::chrono::steady_clock::now()-start >= limit)
                    throw FileError(121,"pipe unavailable");
                changed.wait_for(lock,std::chrono::milliseconds(2));
                if (stopping) throw FileError(aborted,"process terminating");
            }
        }
        struct Closer {
            Impl& owner;
            Va token;
            ~Closer() { if (owner.handles.contains(token)) owner.close(token); }
        } closer{*this,token};
        auto& end = *get(token).end;
        if (!end.message) throw FileError(bad_pipe,"not a message pipe");
        end.whole = true;
        const std::array<Va,7> arguments{token,c.arg(1),c.arg(2),c.arg(3),c.arg(4),c.arg(5),0};
        Call transaction(c.memory,arguments);
        return invoke(lock,"TransactNamedPipe",transaction);
    }

    std::optional<Va> open(Lock& lock, std::string_view name, Call& c) {
        const auto arg = c.arg(0);
        const bool client = name.starts_with("CreateFile");
        if (client && !arg) return std::nullopt;
        if (!arg) throw FileError(3,"missing pipe name");
        auto key = fold_case(name.ends_with('W') ? c.wide(arg) : utf16(c.narrow(arg)));
        if (key.starts_with(uR"(\\?\pipe\)")) key[2] = u'.';
        if (!key.starts_with(uR"(\\.\pipe\)")) {
            if (client) return std::nullopt;
            throw FileError(123,"only local named pipes are supported");
        }
        if (key.size() <= 9 || key.size() > 256) throw FileError(123,"invalid pipe name");
        auto instances = servers(key);
        if (name.starts_with("WaitNamedPipe")) {
            if (instances.empty()) return wait_remote(lock,key,Word(c.arg(1)));
            auto available = [&] {
                for (const auto& ep : instances) if (!ep->closed && ep->listening()) return true;
                return false;
            };
            const auto timeout = Word(c.arg(1)) ? Word(c.arg(1)) : instances.front()->timeout;
            auto ready = [&] {
                instances = servers(key);
                return stopping || instances.empty() || available();
            };
            if (timeout == UINT32_MAX) changed.wait(lock,ready);
            else if (!changed.wait_for(lock,std::chrono::milliseconds(timeout),ready))
                throw FileError(121,"pipe unavailable");
            if (stopping) throw FileError(aborted,"process terminating");
            if (!available()) throw FileError(2,"pipe closed");
            return 1;
        }
        if (name.starts_with("CallNamedPipe")) return call_pipe(lock,key,c);
        const auto access = Word(c.arg(1));
        PipeOpen options{};
        options.server = !client;
        if (!client) {
            const auto mode = Word(c.arg(2));
            const auto count = Word(c.arg(3));
            if (!count || count > 255 || !(access & 3)) throw FileError(87,"invalid pipe configuration");
            if ((mode & ~0xfu) || (access & ~(0xc1dc0003u))) throw FileError(87,"invalid pipe mode");
            if ((mode & 6) == 2) throw FileError(87,"message reads need a message pipe");
            options.message = mode & 4;
            options.whole = mode & 2;
            options.direction = access & 3;
            options.disposition = access & first_instance ? 2 : 3;
            options.count = count == 255 ? UINT32_MAX : count;
            options.timeout = Word(c.arg(6)) ? Word(c.arg(6)) : 50;
            options.inbound = Word(c.arg(5));
            options.outbound = Word(c.arg(4));
            options.access = (access & 1 ? read_access : 0) | (access & 2 ? write_access : 0);
            options.mode = (access & flag_overlapped ? 0u : 0x20u) | (access & 0x80000000u ? 2u : 0u);
            options.nowait = mode & 1;
            options.flags = attributes(c,7);
        } else {
            if (Word(c.arg(4)) != 3) throw FileError(87,"pipe requires OPEN_EXISTING");
            options.access = generic(access) | 0x100080; // SYNCHRONIZE, FILE_READ_ATTRIBUTES
            options.mode = Word(c.arg(5)) & flag_overlapped ? 0 : 0x20;
            options.flags = attributes(c,3);
        }
        if (options.server) publish_name(lock,key,options.disposition == 2);
        if (client && servers(key).empty()) return attach_remote(lock,key,options);
        return attach(key,options);
    }

    bool advance(Request& request) {
        auto& endpoint = *request.end;
        if (endpoint.closed || stopping) throw FileError(aborted,"endpoint closed");
        if (request.kind == Kind::Connect) return !endpoint.listening();
        if (endpoint.listening()) throw FileError(listening,"no pipe client");
        auto& io = *endpoint.io;
        if (endpoint.dropped()) {
            bool rest = false;
            if (request.kind == Kind::Read && request.early && !endpoint.server)
                try { rest = io.peek(nullptr,0).second; } catch (const FileError&) {}
            if (!rest) throw FileError(not_connected,"disconnected by the server");
        }
        std::array<std::byte,65536> bytes;
        const auto n = std::min<std::size_t>(bytes.size(),request.length-request.done);
        if (endpoint.message && request.kind == Kind::Read) return read_message(request);
        if (request.kind == Kind::Read) {
            const auto received = io.try_read(bytes.data(),n);
            if (!received) {
                if (io.nowait()) throw FileError(232,"no pipe data");
                return false;
            }
            if (*received) request.memory->write(request.buffer,bytes.data(),*received);
            request.done = Word(*received);
            return true;
        }
        if (request.kind == Kind::Write) {
            if (!request.mark) {
                const auto waits = !io.nowait();
                if (endpoint.message) {
                    if (!write_message(request)) return false;
                    if (request.done < request.length) return true; // no room, and must not wait
                } else {
                    if (io.peer_closed()) throw FileError(closing,"the reader has gone");
                    // Without waiting it is all, or what waiting reads take.
                    auto part = n;
                    if (!waits && !request.done)
                        if (const auto taken = waiting_reads(endpoint); request.length > endpoint.room()+taken)
                            part = std::min<std::uint64_t>(n,taken);
                    if (part) request.memory->read(request.buffer+request.done,bytes.data(),part);
                    const auto sent = io.try_write(bytes.data(),part);
                    request.done += Word(sent);
                    if (!waits && (!sent || part < n)) return true;
                    if (request.done < request.length) return false;
                }
                if (!request.length || !waits || request.eager) return true;
                request.mark = io.payload_sent();
            }
            if (io.payload_taken()+endpoint.quota() >= *request.mark) return true;
            if (io.peer_closed()) throw FileError(109,"the reader has gone");
            return false;
        }
        return true;
    }

    // What the reads that wait at the other end will take.
    std::uint64_t waiting_reads(const Endpoint& end) const {
        std::uint64_t bytes = 0;
        for (const auto& request : requests)
            if (request.kind == Kind::Read && request.end->io && request.end->io->other_end(*end.io)) bytes += request.length;
        return bytes;
    }

    // The start of the next message; false when none has arrived.
    static bool next_message(Endpoint& end) {
        Word size{};
        const auto [copied,total] = end.io->peek(&size,sizeof size);
        if (copied < sizeof size) return false;
        (void)end.io->try_read(&size,sizeof size);
        end.io->mark(false,sizeof size);
        end.unread = size;
        return true;
    }

    bool read_message(Request& request) {
        auto& end = *request.end;
        bool any = false; // message mode ends with one message
        std::array<std::byte,65536> bytes;
        for (;;) {
            if (!end.unread) {
                if (any && (end.whole || request.done == request.length)) return true;
                bool started = false;
                try { started = next_message(end); }
                catch (const FileError&) { if (!any) throw; }
                if (!started) {
                    if (any) return true;
                    if (end.io->nowait()) throw FileError(232,"no pipe data");
                    return false;
                }
                any = true;
                if (!end.unread && end.whole) return true;
                continue;
            }
            any = true;
            const auto n = std::min<std::size_t>({bytes.size(),request.length-request.done,end.unread});
            if (!n) {
                if (end.whole) throw FileError(more_data,"message is longer than the buffer");
                return true;
            }
            const auto received = end.io->try_read(bytes.data(),n);
            if (!received) {
                // The writer is in the middle of this message.
                if (request.done && !end.whole) return true;
                return false;
            }
            request.memory->write(request.buffer+request.done,bytes.data(),*received);
            request.done += Word(*received);
            end.unread -= Word(*received);
        }
    }

    bool write_message(Request& request) {
        auto& end = *request.end;
        if (end.writer && end.writer != &request) return false;
        if (end.io->peer_closed()) throw FileError(closing,"the reader has gone");
        try {
            if (!end.writer) {
                const auto size = request.length;
                if (end.io->nowait() && size > end.room()+waiting_reads(end)) return true;
                const auto sent = end.io->try_write(&size,sizeof size);
                if (!sent) return end.io->nowait();
                // The length is four bytes in an empty part of a socket
                // buffer; a short write leaves only its tail to send.
                for (auto part = sent; part < sizeof size;)
                    part += end.io->try_write(reinterpret_cast<const std::byte*>(&size)+part,sizeof size-part);
                end.io->mark(true,sizeof size);
                end.writer = &request;
            }
            std::array<std::byte,65536> bytes;
            while (request.done < request.length) {
                const auto n = std::min<std::size_t>(bytes.size(),request.length-request.done);
                request.memory->read(request.buffer+request.done,bytes.data(),n);
                const auto sent = end.io->try_write(bytes.data(),n);
                if (!sent) return false;
                request.done += Word(sent);
            }
        } catch (...) {
            end.writer = nullptr;
            throw;
        }
        end.writer = nullptr;
        return true;
    }

    // Payload bytes that wait to be read: all of them, those of the first
    // message, and a copy of its start (on a byte pipe, of all of them).
    struct Waiting { Word copied{}, total{}, message{}; };
    static Waiting waiting(Endpoint& end, std::span<std::byte> output) {
        Waiting result;
        if (!end.message) {
            const auto [copied,total] = end.io->peek(output.data(),output.size());
            return {Word(copied),Word(total),0};
        }
        std::vector<std::byte> raw(end.io->peek(nullptr,0).second);
        raw.resize(raw.empty() ? 0 : end.io->peek(raw.data(),raw.size()).first);
        std::size_t at = 0;
        Word left = end.unread;
        for (bool first = true;; first = false) {
            if (!left) {
                if (raw.size()-at < sizeof left) break;
                std::memcpy(&left,raw.data()+at,sizeof left);
                at += sizeof left;
            }
            const auto part = std::min<std::size_t>(left,raw.size()-at);
            if (first) result.message = left;
            if (first) {
                const auto copy = std::min(part,output.size()-result.copied);
                if (copy) std::memcpy(output.data()+result.copied,raw.data()+at,copy);
                result.copied += Word(copy);
            }
            result.total += Word(part);
            at += part;
            left = 0;
        }
        result.message -= std::min(result.message,result.copied);
        return result;
    }

    bool blocked(const Request& request) const {
        for (const auto& older : requests) {
            if (&older == &request) break;
            if (older.end == request.end && older.kind == request.kind && !older.mark) return true;
        }
        return false;
    }

    std::function<void()> wake; // those who wait on a pipe handle
    void settled(const Request& request) {
        if (request.signal && request.end->completion.overlapped) return;
        *request.end->signaled = true;
        if (wake) wake();
    }

    void publish(const Request& request, Word failure, bool deferred) {
        auto code = status(failure);
        const auto done = failure && failure != more_data ? 0 : request.done;
        try {
            request.memory->write(request.overlap,std::array<Va,2>{code,done});
        } catch (const MemoryFault&) {
            code = 0xc0000005;
        }
        if (request.signal) request.signal();
        settled(request);
        if (request.routine) request.routine(failure,done);
        if (ports && request.notify && (deferred || !failure))
            ports->complete(request.end->completion,request.overlap,done,code,deferred);
        changed.notify_all();
    }

    // Requests of this process that can go on now. The other end of a pipe
    // sees the effect at once.
    void drive() {
        for (auto it = requests.begin(); it != requests.end();) {
            Word code{};
            try {
                if (blocked(*it) || !advance(*it)) { ++it; continue; }
            } catch (const FileError& e) { code = e.code; }
            catch (const MemoryFault&) { code = 998; }
            publish(*it,code,true);
            it = requests.erase(it);
        }
    }

    void pump() {
        Lock lock(mutex);
        while (!stopping) {
            if (requests.empty()) changed.wait(lock,[&] { return stopping || !requests.empty(); });
            else changed.wait_for(lock,std::chrono::milliseconds(1));
            if (stopping) break;
            drive();
        }
    }

    template<class Predicate>
    bool cancel(Predicate match, Word reason = aborted) {
        bool any = false;
        for (auto it = requests.begin(); it != requests.end();) {
            if (!match(*it)) { ++it; continue; }
            if (it->end->writer == &*it) it->end->writer = nullptr;
            publish(*it,reason,true);
            it = requests.erase(it);
            any = true;
        }
        return any;
    }

    Va issue(Lock& lock, Call& c, Handle h, Kind kind, bool early = false) {
        const auto connect = kind == Kind::Connect;
        const auto overlap = c.arg(connect ? 1 : 4);
        const auto count = connect ? 0 : c.arg(3);
        const auto buffer = connect ? 0 : c.arg(1);
        const auto length = connect ? 0 : Word(c.arg(2));
        if (count) c.memory.write(count,Word{});
        Request request{h.end,&c.memory,kind,c.arg(0),overlap,buffer,length};
        request.early = early;
        const bool waits = !h.end->completion.overlapped || !overlap;
        if (overlap) {
            check(c.memory,overlap,32,Read);
            check(c.memory,overlap,16);
            const auto event = c.memory.read<Va>(overlap+24);
            request.notify = !waits && !(event & 1);
            if (const auto handle = event & ~Va{1}) {
                if (!event_source || !(request.signal = event_source(handle)))
                    throw FileError(6,"invalid OVERLAPPED event");
            }
            c.memory.write<Va>(overlap,status_pending);
        } else if (!connect && !count) throw FileError(87,"no byte count");
        const auto code = start(lock,c,h,request,waits);
        if (code == pending) {
            c.error(pending);
            return 0;
        }
        if (count && !(code && overlap)) c.memory.write(count,request.done);
        if (code) throw FileError(code,"message is longer than the buffer");
        return 1;
    }

    // Starts a request and, if `waits`, sees it through. Returns 0,
    // ERROR_IO_PENDING or ERROR_MORE_DATA, which has moved some data.
    // Other failures leave no trace.
    Word start(Lock& lock, Call& c, const Handle& h, Request& request, bool waits) {
        const auto kind = request.kind;
        const auto connect = kind == Kind::Connect;
        if (connect && !h.end->server) throw FileError(1,"not a pipe server");
        if (connect && h.end->disconnected) {
            const bool nowait = h.end->io->nowait();
            listen(*h.end);
            h.end->io->nowait(nowait);
            changed.notify_all();
        }
        if (connect && !h.end->listening())
            throw FileError(h.end->io->peer_closed() ? closing : connected,"pipe already connected");
        if (connect && h.end->io->nowait()) throw FileError(listening,"waiting for client");
        if (kind == Kind::Read && !(h.access & 1)) throw FileError(5,"pipe read denied");
        if (kind == Kind::Write && !h.writable()) throw FileError(5,"pipe write denied");
        check(c.memory,request.buffer,request.length,kind == Kind::Read ? Write : Read);
        *h.end->signaled = false;
        request.early = request.early || !h.end->dropped();
        const auto finish = [&](Word code) {
            // STATUS_BUFFER_OVERFLOW is a warning: the operation completed.
            if (request.overlap) publish(request,code,code != 0);
            else settled(request);
            drive();
            changed.notify_all();
            return code;
        };
        try {
            if (waits) {
                Wait wait(*this,c);
                while (blocked(request) || !advance(request)) wait.pause(lock);
                return finish(0);
            }
            if (!blocked(request) && advance(request)) return finish(0);
        } catch (const FileError& e) {
            changed.notify_all();
            if (e.code != more_data) throw;
            return finish(more_data);
        }
        if (requests.size() >= limit-first) throw FileError(1816,"too many pending requests");
        if (!worker.joinable()) worker = std::thread([this] { pump(); });
        requests.push_back(request);
        if (h.end->writer == &request) h.end->writer = &requests.back();
        changed.notify_all();
        return pending;
    }

    void close(Va token) {
        const auto h = get(token);
        if (h.flags & 2) throw FileError(6,"protected pipe handle");
        handles.erase(token);
        cancel([&](const Request& r) { return r.handle == token; });
        if (std::ranges::none_of(handles,[&](const auto& item) { return item.second.end == h.end; })) {
            h.end->closed = true;
            if (h.end->server && h.end->ticket && h.end->listening() && h.end->travels()) {
                lent.push_back(std::make_shared<Endpoint>(*h.end));
                lent.back()->closed = false;
                lent.back()->io.reset();
            }
            h.end->waiting.reset();
            h.end->ticket.reset();
            h.end->io.reset();
            drive();
        }
        changed.notify_all();
    }

    Va duplicate(Call& c) {
        const auto source = c.arg(1);
        auto h = get(source);
        const auto flags = Word(c.arg(6));
        if (c.arg(0) != UINT64_MAX || c.arg(2) != UINT64_MAX) throw FileError(6,"nonlocal pipe duplicate");
        if (flags & ~3u) throw FileError(87,"invalid duplicate flags");
        if (!(flags & 2)) {
            const auto desired = generic(Word(c.arg(4)));
            if (desired & ~h.access) throw FileError(5,"pipe access escalation");
            h.access = desired;
        }
        if ((flags & 1) && (h.flags & 2)) throw FileError(6,"protected pipe source");
        h.flags = Word(c.arg(5)) ? 1 : 0;
        check(c.memory,c.arg(3),8);
        const auto token = add(h);
        try { c.memory.write(c.arg(3),token); }
        catch (...) { handles.erase(token); throw; }
        if (flags & 1) close(source);
        return 1;
    }

    Va invoke(Lock& lock, std::string_view name, Call& c) {
        const auto token = c.arg(0);
        if (name == "DuplicateHandle") return duplicate(c);
        auto h = get(token);
        auto& ep = *h.end;
        auto& m = c.memory;
        if (name == "CloseHandle") {
            if (h.flags & 2) return c.protected_close();
            close(token);
            return 1;
        }
        if (name == "GetHandleInformation") { m.write(c.arg(1),h.flags); return 1; }
        if (name == "SetHandleInformation") {
            const auto mask = Word(c.arg(1));
            if (mask & ~3u) throw FileError(87,"invalid pipe flags");
            get(token).flags = (h.flags & ~mask) | (Word(c.arg(2)) & mask);
            return 1;
        }
        if (name == "GetFileType") return 3;
        if (name == "GetNamedPipeInfo") {
            if (!(h.access & 1) && !(h.writable() && (h.access & 0x80)))
                throw FileError(5,"pipe attributes access denied");
            const std::array<Word,4> values{Word(ep.server)|(ep.message ? 4u : 0u),ep.outbound,ep.inbound,
                                            std::min(255u,ep.max_instances)};
            for (unsigned i=1;i<=values.size();++i)
                if (c.arg(i)) m.check_write(c.arg(i),sizeof(Word));
            for (unsigned i=1;i<=values.size();++i)
                if (c.arg(i)) m.write(c.arg(i),values[i-1]);
            return 1;
        }
        if (name == "CreateIoCompletionPort") {
            if (!ports) throw FileError(50,"completion ports unavailable");
            return ports->create(c,&ep.completion);
        }
        if (name == "SetFileCompletionNotificationModes") {
            const auto flags = static_cast<std::uint8_t>(c.arg(1));
            if ((flags & ~3u) || ((flags & 1) && !ep.completion.overlapped))
                throw FileError(87,"invalid pipe notification mode");
            ep.completion.modes |= flags;
            return 1;
        }
        if (name == "SetNamedPipeHandleState") {
            if (c.arg(2) || c.arg(3)) throw FileError(87,"not a remote pipe");
            if (c.arg(1)) {
                const auto mode = m.read<Word>(c.arg(1));
                if ((mode & ~3u) || ((mode & 2) && !ep.message)) throw FileError(87,"invalid pipe mode");
                ep.whole = mode & 2;
                ep.io->nowait(mode & 1);
            }
            return 1;
        }
        if (name.starts_with("GetNamedPipeHandleState")) {
            if (c.arg(3) || c.arg(4) || c.arg(5)) throw FileError(87,"not a remote pipe");
            if (c.arg(1)) m.write(c.arg(1),Word(ep.io->nowait())|(ep.whole ? 2u : 0u));
            if (c.arg(2)) m.write(c.arg(2),Word(servers(ep.name).size()));
            return 1;
        }
        if (name == "GetNamedPipeClientProcessId" || name == "GetNamedPipeServerProcessId") {
            if (!c.arg(1)) throw FileError(122,"no room for the process id");
            const bool own = ep.server == (name == "GetNamedPipeServerProcessId");
            if (ep.server && !own && !ep.peer) throw FileError(1168,"no client");
            if (!ep.server && ep.dropped()) throw FileError(not_connected,"disconnected by the server");
            m.write(c.arg(1),own ? ProcessApi::current_id() : ep.peer);
            return 1;
        }
        if (name == "ConnectNamedPipe") return issue(lock,c,h,Kind::Connect);
        if (name == "DisconnectNamedPipe") {
            if (!ep.server) throw FileError(6,"not a pipe server");
            if (ep.disconnected) throw FileError(not_connected,"pipe not connected");
            ep.waiting.reset();
            ep.ticket.reset();
            ep.disconnected = true;
            ep.unread = 0;
            ep.writer = nullptr;
            ep.peer = 0;
            ep.io->drop();
            cancel([&](const Request& r) { return r.end == h.end; },not_connected);
            drive();
            changed.notify_all();
            return 1;
        }
        if (name == "ReadFile") return issue(lock,c,h,Kind::Read);
        if (name == "WriteFile") return issue(lock,c,h,Kind::Write);
        if (name == "TransactNamedPipe") {
            // (pipe, request, bytes, reply, bytes, count*, OVERLAPPED*)
            if (!ep.whole) throw FileError(bad_pipe,"transactions need message reads");
            if (!(h.access & 1) || !h.writable()) throw FileError(5,"pipe transaction denied");
            if (ep.listening() || ep.dropped()) throw FileError(233,"no process is on the other end");
            check(m,c.arg(1),Word(c.arg(2)),Read);
            if (waiting(ep,{}).total) throw FileError(231,"an unread message is in the way");
            Request request{h.end,&m,Kind::Write,token,0,c.arg(1),Word(c.arg(2))};
            request.eager = true;
            {
                Wait wait(*this,c);
                while (blocked(request) || !advance(request)) wait.pause(lock);
            }
            drive(); // the other end may be waiting for this
            const std::array<Va,5> read{token,c.arg(3),c.arg(4),c.arg(5),c.arg(6)};
            Call reply(m,read);
            const auto done = issue(lock,reply,h,Kind::Read,true);
            if (!done) c.error(reply.error());
            return done;
        }
        if (name == "PeekNamedPipe") {
            if (!(h.access & 1)) throw FileError(5,"pipe read denied");
            if (ep.listening()) throw FileError(bad_pipe,"pipe waiting");
            if (ep.dropped()) throw FileError(ep.server ? bad_pipe : not_connected,"pipe disconnected");
            std::array<std::byte,65536> bytes;
            const auto n = std::min<std::size_t>(bytes.size(),Word(c.arg(2)));
            check(m,c.arg(1),n);
            const auto found = waiting(ep,std::span(bytes).first(n));
            if (found.copied) m.write(c.arg(1),bytes.data(),found.copied);
            if (c.arg(3)) m.write(c.arg(3),found.copied);
            if (c.arg(4)) m.write(c.arg(4),found.total);
            // A byte pipe has no messages, which Windows reports in this way.
            if (c.arg(5)) m.write(c.arg(5),ep.message ? found.message : 0u-found.copied);
            return 1;
        }
        if (name == "GetOverlappedResult") {
            const auto request = c.arg(1);
            check(m,request,16,Read);
            check(m,c.arg(2),4);
            auto ready = [&] {
                return stopping || ep.closed || std::ranges::none_of(requests,[&](const Request& r) {
                    return r.end == h.end && r.overlap == request;
                });
            };
            if (c.arg(3)) changed.wait(lock,ready);
            const auto code = m.read<Word>(request);
            if (code == status_pending) throw FileError(incomplete,"pipe I/O incomplete");
            m.write(c.arg(2),m.read<Word>(request+8));
            if (code) throw FileError(error(code),"pipe request failed");
            return 1;
        }
        if (name == "CancelIo" || name == "CancelIoEx") {
            const bool all = name == "CancelIoEx";
            const auto requested = all ? c.arg(1) : 0;
            const auto caller = std::this_thread::get_id();
            const auto any = cancel([&](const Request& r) {
                return r.end == h.end && (all || r.thread == caller) && (!requested || requested == r.overlap);
            });
            if (all && !any) throw FileError(1168,"pipe request not found");
            return 1;
        }
        if (name == "FlushFileBuffers") {
            while (true) {
                if (stopping || ep.closed) throw FileError(aborted,"pipe closed");
                if (ep.listening() || ep.dropped()) throw FileError(233,"waiting for client");
                const auto writing = std::ranges::any_of(requests,[&](const Request& r) {
                    return r.end == h.end && r.kind == Kind::Write;
                });
                if (!writing && !ep.io->queued()) return 1;
                if (ep.io->peer_closed()) throw FileError(109,"the reader has gone");
                changed.wait_for(lock,std::chrono::milliseconds(1));
            }
        }
        if (name == "NtSetInformationFile") {
            const auto finish = [&](Word status) -> Va {
                m.write(c.arg(1),std::array<Va,2>{status,0});
                return status;
            };
            m.check_write(c.arg(1),16);
            if (Word(c.arg(4)) != 23) return finish(0xc0000003u);
            if (Word(c.arg(3)) < 8) return finish(0xc0000004u);
            const auto mode = m.read<std::array<Word,2>>(c.arg(2));
            if (!(h.access & 0x100)) return finish(0xc0000022u);
            if (mode[0] > 1 || mode[1] > 1 || (mode[0] && !ep.message)) return finish(0xc000000du);
            ep.whole = mode[0];
            ep.io->nowait(mode[1]);
            return finish(0);
        }
        if (name == "NtQueryInformationFile" || name == "NtQueryVolumeInformationFile") {
            const auto kind = Word(c.arg(4));
            const auto finish = [&](Word status,Word size=0)->Va {
                m.write(c.arg(1),std::array<Va,2>{status,size});
                return status;
            };
            m.check_write(c.arg(1),16);
            std::array<Word,10> result{};
            Word length = 4;
            if (name == "NtQueryInformationFile" && (kind == 23 || kind == 24) && !(h.access & 0x80))
                return finish(0xc0000022u);
            if (name == "NtQueryInformationFile" && kind == 9) { // the name after \Device\NamedPipe
                const auto text = std::u16string_view(ep.name).substr(8);
                const auto bytes = Word(2*text.size()), space = Word(c.arg(3));
                if (space < 8) return finish(0xc0000004u);
                const auto copied = std::min(bytes,(space-4) & ~1u);
                m.write(c.arg(2),bytes);
                m.write(c.arg(2)+4,text.data(),copied);
                return finish(copied < bytes ? status_overflow : 0,4+copied);
            }
            if (name == "NtQueryVolumeInformationFile" && kind == 4) {
                result[0] = 0x11; // FILE_DEVICE_NAMED_PIPE
                length = 8;
            } else if (name == "NtQueryInformationFile" && kind == 8) result[0] = h.access;
            else if (name == "NtQueryInformationFile" && kind == 16) result[0] = ep.mode;
            else if (name == "NtQueryInformationFile" && kind == 23) {
                result[0] = ep.whole;
                result[1] = ep.io->nowait();
                length = 8;
            } else if (name == "NtQueryInformationFile" && kind == 24) {
                // MS-FSCC FilePipeLocalInformation. The quotas have a fixed
                // server perspective; availability depends on the caller's end.
                length = 40;
                if (Word(c.arg(3)) < length) return finish(0xc0000004u);
                Word state = ep.listening() ? 2 : 3;
                Word available{};
                if (!ep.listening()) {
                    try { available = waiting(ep,{}).total; }
                    catch (const FileError& e) {
                        if (e.code != 109) throw;
                        state = 4; // closing, peer has drained and disconnected
                    }
                }
                const auto quota = ep.server ? ep.outbound : ep.inbound;
                const auto remaining = quota ? Word(ep.room()) : 0u;
                result = {Word(ep.message),ep.direction-1,ep.max_instances,Word(servers(ep.name).size()),
                          ep.inbound,available,ep.outbound,remaining,state,Word(ep.server)};
            } else return finish(0xc0000003u);
            if (Word(c.arg(3)) < length) return finish(0xc0000004u);
            m.write(c.arg(2),result.data(),length);
            return finish(0,length);
        }
        throw FileError(6,"invalid named pipe operation");
    }
};

NamedPipes::NamedPipes(CompletionPorts* ports, Files& files) : impl_(std::make_unique<Impl>(ports,files)) {}
NamedPipes::~NamedPipes() { request_stop(); }

void NamedPipes::bind_events(std::function<std::function<void()>(Va)> events) {
    impl_->event_source = std::move(events);
}

std::optional<Word> NamedPipes::native(Call& c, const Io& io) {
    if (!owns(io.handle)) return std::nullopt;
    Impl::Lock lock(impl_->mutex);
    try {
        if (impl_->stopping) return status_cancelled;
        const auto h = impl_->get(io.handle);
        const auto kind = io.kind == Io::listen ? Kind::Connect : io.kind == Io::read ? Kind::Read : Kind::Write;
        Request request{h.end,&c.memory,kind,io.handle,io.block,io.buffer,io.length};
        request.signal = io.signal;
        request.routine = io.routine;
        request.notify = io.port;
        const auto code = impl_->start(lock,c,h,request,!h.end->completion.overlapped);
        return code == pending ? status_pending : status(code);
    } catch (const MemoryFault&) { return 0xc0000005u; }
      catch (const FileError& e) {
          switch (e.code) {
          case 1: return 0xc00000afu;         // STATUS_ILLEGAL_FUNCTION
          case 5: return 0xc0000022u;
          case 6: return 0xc0000008u;
          case bad_pipe: return 0xc00000adu;  // STATUS_INVALID_PIPE_STATE
          case closing: return io.kind == Io::read ? 0xc00000d9u : status_closing; // STATUS_PIPE_EMPTY
          case connected: return 0xc00000b2u;
          case listening: return 0xc00000b3u;
          default: return status(e.code);
          }
      }
}

WaitSource NamedPipes::wait_source(Va token, std::function<void()> wake) {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->handles.find(token);
    if (it == impl_->handles.end()) return {{},6};
    if (!(it->second.access & 0x100000)) return {{},5}; // SYNCHRONIZE
    impl_->wake = std::move(wake);
    return {[signaled = it->second.end->signaled] { return signaled->load(); }};
}

std::optional<std::u16string> NamedPipes::name(Va token) {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->handles.find(token);
    if (it == impl_->handles.end()) return std::nullopt;
    return it->second.end->name;
}

bool NamedPipes::cancel_wait(unsigned thread) {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->waits.find(thread);
    if (it == impl_->waits.end()) return false;
    it->second = true;
    impl_->changed.notify_all();
    return true;
}

void NamedPipes::request_stop() {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->stopping) return;
        impl_->stopping = true;
        impl_->cancel([](const Request&) { return true; });
        impl_->handles.clear();
        impl_->changed.notify_all();
    }
    impl_->directory.stop();
    if (impl_->worker.joinable()) impl_->worker.join();
}

std::shared_ptr<Pipe> NamedPipes::redirect(Va token, bool input) {
    std::lock_guard lock(impl_->mutex);
    const auto& handle = impl_->get(token);
    if (!(handle.flags & 1) || !(input ? (handle.access & 1) != 0 : handle.writable()))
        throw FileError(6,"pipe cannot be inherited for requested direction");
    if (handle.end->listening()) throw FileError(233,"pipe is not connected");
    return handle.end->io;
}

bool NamedPipes::supports(std::string_view name) {
    return nt_open_service(name) || std::ranges::find(operations,name) != std::end(operations);
}

std::optional<Va> NamedPipes::dispatch(std::string_view name, Call& c) {
    if (nt_open_service(name) || name=="NtCreateNamedPipeFile" || name=="ZwCreateNamedPipeFile") {
        Impl::Lock lock(impl_->mutex);
        return impl_->native_open(lock,name,c);
    }
    const bool open = name.starts_with("CreateNamedPipe") || name.starts_with("WaitNamedPipe") ||
                      name.starts_with("CallNamedPipe") ||
                      name == "CreateFileW" || name == "CreateFileA";
    if (!open && !owns(c.arg(name == "DuplicateHandle" ? 1 : 0))) return std::nullopt;
    if (name.starts_with("WaitFor")) return std::nullopt; // see wait_source
    const bool native_query = name=="NtQueryInformationFile" || name=="NtSetInformationFile" || name=="NtQueryVolumeInformationFile";
    try {
        Impl::Lock lock(impl_->mutex);
        if (impl_->stopping) throw FileError(aborted,"process terminating");
        if (open) return impl_->open(lock,name,c);
        return impl_->invoke(lock,name,c);
    } catch (const FileError& e) {
        if (native_query) return e.code == 998 ? 0xc0000005u : 0xc0000008u;
        c.error(e.code);
    } catch (const MemoryFault&) {
        if (native_query) return 0xc0000005u;
        c.error(998);
    } catch (const std::bad_alloc&) {
        if (native_query) return 0xc0000017u;
        c.error(8);
    }
    return name.starts_with("Create") && name != "CreateIoCompletionPort" ? UINT64_MAX : 0;
}

void NamedPipes::bind_shared(std::shared_ptr<darwin::Shared> arena) {
    impl_->arena = std::move(arena);
    // Another process has given a client the waiting end of an instance.
    impl_->arena->on_bell([impl = impl_.get()] {
        std::lock_guard lock(impl->mutex);
        for (auto& [token,handle] : impl->handles)
            if (handle.end->ticket && handle.end->waiting && !handle.end->listening()) impl->changed.notify_all();
    });
}

std::vector<Va> NamedPipes::inheritable() const {
    std::lock_guard lock(impl_->mutex);
    std::vector<Va> result;
    for (const auto& [token,handle] : impl_->handles) if (handle.flags & 1) result.push_back(token);
    return result;
}

std::optional<Transfer> NamedPipes::export_handle(Va token) {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->handles.find(token);
    if (it == impl_->handles.end()) return std::nullopt;
    auto& end = *it->second.end;
    if (end.closed || !end.io) throw FileError(6,"closed pipe");
    const bool listening = end.listening();
    if (listening && !end.ticket) {
        if (!impl_->arena) throw FileError(50,"listening pipe stays in its process");
        SyncState state;
        state.count = 1;
        end.ticket = impl_->arena->create({},static_cast<std::uint8_t>(ObjectType::Semaphore),state).share;
        if (!end.ticket) throw FileError(1450,"too many shared objects");
    }
    Transfer out;
    out.kind = Transfer::Kind::named_pipe;
    out.access = it->second.access;
    out.flags = it->second.flags;
    out.put(end.name);
    for (const Word value : {Word(end.server),end.direction,end.max_instances,end.timeout,end.inbound,end.outbound,end.mode,
                             end.peer,Word(end.message),Word(end.whole),end.unread,Word(end.completion.overlapped),
                             Word(end.io->nowait()),Word(end.disconnected),Word(listening)}) out.put(value);
    out.put(Word(end.io->side()));
    out.fds.add(end.io->copy_descriptor());
    out.fds.add(end.io->copy_meter());
    if (listening) {
        out.fds.add(end.waiting->copy_descriptor());
        out.put(Word(end.ticket->index()));
        out.put(end.ticket->generation());
        out.shared.emplace(end.ticket->index(),end.ticket->generation());
        darwin::Shared::Hold hold(*impl_->arena);
        ++end.ticket->object().sync.pulses;
    }
    return out;
}

Va NamedPipes::import_handle(Transfer& from, unsigned access, unsigned flags, Va exact) {
    Transfer::Reader in(from);
    const auto end = std::make_shared<Endpoint>();
    end->name = in.text();
    end->server = in.next<Word>();
    for (auto* field : {&end->direction,&end->max_instances,&end->timeout,&end->inbound,&end->outbound,&end->mode,&end->peer})
        *field = in.next<Word>();
    end->message = in.next<Word>();
    end->whole = in.next<Word>();
    end->unread = in.next<Word>();
    end->completion.overlapped = in.next<Word>();
    const bool nowait = in.next<Word>();
    end->disconnected = in.next<Word>();
    const bool listening = in.next<Word>();
    const auto side = in.next<Word>();
    const int io = from.fds.take(0), meter = from.fds.take(1);
    if (io < 0) throw FileError(6,"missing pipe");
    end->io = Pipe::adopt(io,meter,side);
    end->io->nowait(nowait);
    if (listening) {
        const int waiting = from.fds.take(2);
        if (waiting < 0) throw FileError(6,"missing pipe");
        end->waiting = Pipe::adopt(waiting,end->io->copy_meter(),side^1);
        const auto index = in.next<Word>();
        if (impl_->arena) end->ticket = impl_->arena->adopt(index,in.next<Word>()).share;
        if (!end->ticket) throw FileError(6,"pipe instance has gone");
    }
    if (end->server) impl_->directory.serve(); // clients can find it here too
    std::lock_guard lock(impl_->mutex);
    const auto token = impl_->add({end,flags,access},exact);
    if (listening) {
        darwin::Shared::Hold hold(*impl_->arena);
        if (auto& travelling = end->ticket->object().sync.pulses) --travelling;
    }
    return token;
}

} // namespace transmute::win64
