#include "win64/runtime/named_pipes.hpp"

#include "win64/abi/call.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/completion.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/nt_open.hpp"
#include "win64/runtime/process.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <list>
#include <map>
#include <mutex>
#include <thread>

namespace transmute::win64 {
namespace {
using Pipe = darwin::Pipe;
using Word = std::uint32_t;
constexpr Word connected = 535, listening = 536, aborted = 995, incomplete = 996, pending = 997;
constexpr Word status_pending = 0x103, status_cancelled = 0xc0000120, status_broken = 0xc000014b;
constexpr Word read_access = 0x120089, write_access = 0x120116;
constexpr Word flag_overlapped = 0x40000000, first_instance = 0x80000;
constexpr std::string_view operations[]{
    "CreateNamedPipeA","CreateNamedPipeW","ConnectNamedPipe","DisconnectNamedPipe",
    "WaitNamedPipeA","WaitNamedPipeW","CreateFileA","CreateFileW","CancelIoEx","CancelIo",
    "CreateIoCompletionPort","GetOverlappedResult","SetFileCompletionNotificationModes",
    "FlushFileBuffers","GetNamedPipeClientProcessId","GetNamedPipeServerProcessId","GetNamedPipeInfo",
    "NtCreateNamedPipeFile","ZwCreateNamedPipeFile"
};
} // namespace

namespace {
struct Endpoint {
    std::u16string name;
    Pipe::Ptr io;
    Pipe::Ptr waiting;
    bool server{}, closed{};
    Word direction{}, max_instances{}, timeout{}, inbound{}, outbound{}, mode{};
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
    return 0xc0000005;
}
Word error(Word code) {
    if (code == status_cancelled) return aborted;
    if (code == status_broken) return 109;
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
    std::thread::id thread{std::this_thread::get_id()};
    bool notify{};
    std::function<void()> signal{};
};

} // namespace

struct NamedPipes::Impl {
    using Lock = std::unique_lock<std::mutex>;
    CompletionPorts* ports;
    std::function<std::function<void()>(Va)> event_source;
    std::map<Va,Handle> handles;
    Va next{first};
    std::mutex mutex;
    std::condition_variable changed;
    std::list<Request> requests;
    std::thread worker;
    bool stopping{};

    explicit Impl(CompletionPorts* ports) : ports(ports) {}

    Handle& get(Va token) {
        const auto it = handles.find(token);
        if (it == handles.end()) throw FileError(6,"stale named pipe handle");
        return it->second;
    }

    Va add(Handle handle) {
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
        return result;
    }

    static void listen(Endpoint& end) {
        auto pair = Pipe::duplex(end.inbound,end.outbound);
        end.inbound = pair[1]->capacity();
        end.outbound = pair[0]->capacity();
        end.io = std::move(pair[0]);
        end.waiting = std::move(pair[1]);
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
                if (original.max_instances != options.count || original.direction != options.direction ||
                    original.timeout != options.timeout) throw FileError(5,"inconsistent pipe configuration");
                if (instances.size() >= options.count) throw FileError(231,"pipe instance limit");
            }
            end->max_instances = options.count;
            end->timeout = options.timeout;
            end->direction = options.direction;
            end->inbound = options.inbound;
            end->outbound = options.outbound;
            listen(*end);
            end->io->nowait(options.nowait);
        } else {
            if (instances.empty()) throw FileError(2,"pipe not found");
            for (const auto& server : instances) if (server->waiting) {
                selected = server;
                break;
            }
            if (!selected) throw FileError(231,"all pipe instances busy");
            if (((options.access & 1) && !(selected->direction & 2)) ||
                ((options.access & 6) && !(selected->direction & 1))) throw FileError(5,"wrong pipe access");
            end->direction = selected->direction;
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
        if (selected) selected->waiting.reset();
        changed.notify_all();
        return token;
    }

    std::optional<Va> native_open(std::string_view name, Call& c) {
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
                if (type & 1) return failure(unsupported); // message pipes require message boundaries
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
            attach(key,options,[&](Va token,Word information) {
                c.memory.write(io,std::array<Va,2>{0,information});
                c.memory.write(output,token);
            });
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

    std::optional<Va> open(Lock& lock, std::string_view name, Call& c) {
        const auto arg = c.arg(0);
        const bool client = name.starts_with("CreateFile");
        if (client && !arg) return std::nullopt;
        if (!arg) throw FileError(123,"missing pipe name");
        auto key = fold_case(name.ends_with('W') ? c.wide(arg) : utf16(c.narrow(arg)));
        if (key.starts_with(uR"(\\?\pipe\)")) key[2] = u'.';
        if (!key.starts_with(uR"(\\.\pipe\)")) {
            if (client) return std::nullopt;
            throw FileError(123,"only local named pipes are supported");
        }
        if (key.size() <= 9 || key.size() > 256) throw FileError(123,"invalid pipe name");
        auto instances = servers(key);
        if (name.starts_with("WaitNamedPipe")) {
            if (instances.empty()) throw FileError(2,"pipe not found");
            auto available = [&] {
                for (const auto& ep : instances) if (!ep->closed && ep->waiting) return true;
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
        const auto access = Word(c.arg(1));
        PipeOpen options{};
        options.server = !client;
        if (!client) {
            const auto mode = Word(c.arg(2));
            const auto count = Word(c.arg(3));
            if (!count || count > 255 || !(access & 3)) throw FileError(87,"invalid pipe configuration");
            if ((mode & ~9u) || (access & ~(0xc00c0003u)))
                throw FileError(50,"unsupported pipe mode");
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
            options.access = generic(access);
            options.mode = Word(c.arg(5)) & flag_overlapped ? 0 : 0x20;
            options.flags = attributes(c,3);
        }
        return attach(key,options);
    }

    bool advance(Request& request) {
        auto& endpoint = *request.end;
        if (endpoint.closed || stopping) throw FileError(aborted,"endpoint closed");
        if (request.kind == Kind::Connect) return !endpoint.waiting;
        if (endpoint.waiting) throw FileError(listening,"no pipe client");
        auto& io = *endpoint.io;
        std::array<std::byte,65536> bytes;
        const auto n = std::min<std::size_t>(bytes.size(),request.length-request.done);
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
            if (n) request.memory->read(request.buffer+request.done,bytes.data(),n);
            request.done += Word(io.try_write(bytes.data(),n));
            return request.done == request.length || io.nowait();
        }
        return true;
    }

    bool blocked(const Request& request) const {
        for (const auto& older : requests) {
            if (&older == &request) break;
            if (older.end == request.end && older.kind == request.kind) return true;
        }
        return false;
    }

    void publish(const Request& request, Word failure, bool deferred) {
        auto code = status(failure);
        try {
            request.memory->write(request.overlap,std::array<Va,2>{code,request.done});
        } catch (const MemoryFault&) {
            code = 0xc0000005;
        }
        if (request.signal) request.signal();
        if (ports && request.notify && (deferred || !failure))
            ports->complete(request.end->completion,request.overlap,request.done,code,deferred);
        changed.notify_all();
    }

    void pump() {
        Lock lock(mutex);
        while (!stopping) {
            if (requests.empty()) changed.wait(lock,[&] { return stopping || !requests.empty(); });
            else changed.wait_for(lock,std::chrono::milliseconds(1));
            if (stopping) break;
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
    }

    template<class Predicate>
    bool cancel(Predicate match) {
        bool any = false;
        for (auto it = requests.begin(); it != requests.end();) {
            if (!match(*it)) { ++it; continue; }
            publish(*it,aborted,true);
            it = requests.erase(it);
            any = true;
        }
        return any;
    }

    Va issue(Lock& lock, Call& c, Handle h, Kind kind) {
        const auto connect = kind == Kind::Connect;
        const auto overlap = c.arg(connect ? 1 : 4);
        const auto count = connect ? 0 : c.arg(3);
        const auto buffer = connect ? 0 : c.arg(1);
        const auto length = connect ? 0 : Word(c.arg(2));
        if (connect && !h.end->server) throw FileError(6,"not a pipe server");
        if (connect && !h.end->waiting) throw FileError(connected,"pipe already connected");
        if (kind == Kind::Read && !(h.access & 1)) throw FileError(5,"pipe read denied");
        if (kind == Kind::Write && !h.writable()) throw FileError(5,"pipe write denied");
        if (count) c.memory.write(count,Word{});
        check(c.memory,buffer,length,kind == Kind::Read ? Write : Read);
        Request request{h.end,&c.memory,kind,c.arg(0),overlap,buffer,length};
        if (!h.end->completion.overlapped) {
            if (overlap || (!connect && !count)) throw FileError(87,"synchronous pipe request");
            if (connect && h.end->io->nowait()) throw FileError(listening,"waiting for client");
            while (!advance(request)) changed.wait_for(lock,std::chrono::milliseconds(1));
            if (count) c.memory.write(count,request.done);
            changed.notify_all();
            return 1;
        }
        if (!overlap) throw FileError(87,"missing OVERLAPPED");
        check(c.memory,overlap,32,Read);
        check(c.memory,overlap,16);
        const auto event = c.memory.read<Va>(overlap+24);
        request.notify = !(event & 1);
        for (const auto& other : requests)
            if (other.overlap == overlap) throw FileError(87,"reused pending OVERLAPPED");
        if (auto handle = event & ~Va{1}) {
            if (!event_source || !(request.signal = event_source(handle)))
                throw FileError(6,"invalid OVERLAPPED event");
        }
        if (!blocked(request) && advance(request)) {
            publish(request,0,false);
            if (count) c.memory.write(count,request.done);
            return 1;
        }
        if (requests.size() >= limit-first) throw FileError(1816,"too many pending requests");
        if (!worker.joinable()) worker = std::thread([this] { pump(); });
        requests.push_back(request);
        try { c.memory.write(overlap,std::array<Va,2>{status_pending,request.done}); }
        catch (...) { requests.pop_back(); throw; }
        changed.notify_all();
        c.error(pending);
        return 0;
    }

    void close(Va token) {
        const auto h = get(token);
        if (h.flags & 2) throw FileError(6,"protected pipe handle");
        handles.erase(token);
        cancel([&](const Request& r) { return r.handle == token; });
        if (std::ranges::none_of(handles,[&](const auto& item) { return item.second.end == h.end; })) {
            h.end->closed = true;
            h.end->waiting.reset();
            h.end->io.reset();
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
            const std::array<Word,4> values{Word(ep.server),ep.outbound,ep.inbound,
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
                if (mode & ~1u) throw FileError(87,"byte pipe mode");
                ep.io->nowait(mode);
            }
            return 1;
        }
        if (name.starts_with("GetNamedPipeHandleState")) {
            if (c.arg(3) || c.arg(4) || c.arg(5)) throw FileError(87,"not a remote pipe");
            if (c.arg(1)) m.write(c.arg(1),Word(ep.io->nowait()));
            if (c.arg(2)) m.write(c.arg(2),Word(servers(ep.name).size()));
            return 1;
        }
        if (name == "GetNamedPipeClientProcessId" || name == "GetNamedPipeServerProcessId") {
            if (ep.waiting) throw FileError(233,"not connected");
            // Both named ends originate in this same guest process. The
            // child inherits an existing end instead of opening a new one.
            m.write(c.arg(1),ProcessApi::current_id());
            return 1;
        }
        if (name == "ConnectNamedPipe") return issue(lock,c,h,Kind::Connect);
        if (name == "DisconnectNamedPipe") {
            if (!ep.server) throw FileError(6,"not a pipe server");
            if (ep.waiting) throw FileError(233,"pipe not connected");
            auto previous = ep.io;
            listen(ep);
            ep.io->nowait(previous->nowait());
            previous->disconnect();
            cancel([&](const Request& r) { return r.end == h.end; });
            changed.notify_all();
            return 1;
        }
        if (name == "ReadFile") return issue(lock,c,h,Kind::Read);
        if (name == "WriteFile") return issue(lock,c,h,Kind::Write);
        if (name == "PeekNamedPipe") {
            if (!(h.access & 1)) throw FileError(5,"pipe read denied");
            if (ep.waiting) throw FileError(listening,"pipe waiting");
            std::array<std::byte,65536> bytes;
            const auto n = std::min<std::size_t>(bytes.size(),Word(c.arg(2)));
            check(m,c.arg(1),n);
            const auto [copied,total] = ep.io->peek(bytes.data(),n);
            if (copied) m.write(c.arg(1),bytes.data(),copied);
            if (c.arg(3)) m.write(c.arg(3),Word(copied));
            if (c.arg(4)) m.write(c.arg(4),Word(total));
            if (c.arg(5)) m.write(c.arg(5),Word{});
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
                if (ep.waiting) throw FileError(233,"waiting for client");
                const auto writing = std::ranges::any_of(requests,[&](const Request& r) {
                    return r.end == h.end && r.kind == Kind::Write;
                });
                if (!writing && !ep.io->queued()) return 1;
                changed.wait_for(lock,std::chrono::milliseconds(1));
            }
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
            if (name == "NtQueryVolumeInformationFile" && kind == 4) {
                result[0] = 0x11; // FILE_DEVICE_NAMED_PIPE
                length = 8;
            } else if (name == "NtQueryInformationFile" && kind == 8) result[0] = h.access;
            else if (name == "NtQueryInformationFile" && kind == 16) result[0] = ep.mode;
            else if (name == "NtQueryInformationFile" && kind == 23) {
                result[1] = ep.io->nowait();
                length = 8;
            } else if (name == "NtQueryInformationFile" && kind == 24) {
                // MS-FSCC FilePipeLocalInformation. The quotas have a fixed
                // server perspective; availability depends on the caller's end.
                length = 40;
                if (Word(c.arg(3)) < length) return finish(0xc0000004u);
                Word state = ep.waiting ? 2 : 3;
                Word available{};
                if (!ep.waiting) {
                    try { available = Word(ep.io->peek(nullptr,0).second); }
                    catch (const FileError& e) {
                        if (e.code != 109) throw;
                        state = 4; // closing, peer has drained and disconnected
                    }
                }
                const auto quota = ep.server ? ep.outbound : ep.inbound;
                const auto queued = ep.io->queued();
                const auto remaining = queued < quota ? quota - Word(queued) : 0u;
                result = {0,ep.direction-1,ep.max_instances,Word(servers(ep.name).size()),
                          ep.inbound,available,ep.outbound,remaining,state,Word(ep.server)};
            } else return finish(0xc0000003u);
            if (Word(c.arg(3)) < length) return finish(0xc0000004u);
            m.write(c.arg(2),result.data(),length);
            return finish(0,length);
        }
        throw FileError(6,"invalid named pipe operation");
    }
};

NamedPipes::NamedPipes(CompletionPorts* ports) : impl_(std::make_unique<Impl>(ports)) {}
NamedPipes::~NamedPipes() { request_stop(); }

void NamedPipes::bind_events(std::function<std::function<void()>(Va)> events) {
    impl_->event_source = std::move(events);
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
    if (impl_->worker.joinable()) impl_->worker.join();
}

std::shared_ptr<Pipe> NamedPipes::redirect(Va token, bool input) {
    std::lock_guard lock(impl_->mutex);
    const auto& handle = impl_->get(token);
    if (!(handle.flags & 1) || !(input ? (handle.access & 1) != 0 : handle.writable()))
        throw FileError(6,"pipe cannot be inherited for requested direction");
    if (handle.end->waiting) throw FileError(233,"pipe is not connected");
    return handle.end->io;
}

bool NamedPipes::supports(std::string_view name) {
    return nt_open_service(name) || std::ranges::find(operations,name) != std::end(operations);
}

std::optional<Va> NamedPipes::dispatch(std::string_view name, Call& c) {
    if (nt_open_service(name) || name=="NtCreateNamedPipeFile" || name=="ZwCreateNamedPipeFile") {
        Impl::Lock lock(impl_->mutex);
        return impl_->native_open(name,c);
    }
    const bool open = name.starts_with("CreateNamedPipe") || name.starts_with("WaitNamedPipe") ||
                      name == "CreateFileW" || name == "CreateFileA";
    if (!open && !owns(c.arg(name == "DuplicateHandle" ? 1 : 0))) return std::nullopt;
    const bool native_query = name=="NtQueryInformationFile" || name=="NtQueryVolumeInformationFile";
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

} // namespace transmute::win64
