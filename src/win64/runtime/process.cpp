#include "win64/runtime/process.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/handle_transfer.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/console.hpp"
#include "win64/runtime/deadline.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/environment.hpp"
#include "win64/runtime/mailslots.hpp"
#include "win64/runtime/named_pipes.hpp"
#include "win64/runtime/jobs.hpp"
#include "win64/runtime/object_names.hpp"
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <sys/stat.h>

namespace transmute::win64 {

std::vector<std::u16string> split_command_line(std::u16string_view command) {
    std::vector<std::u16string> args;
    if (command.empty()) return args;
    auto space = [](char16_t ch) { return ch == u' ' || ch == u'\t'; };
    std::size_t pos = 0;
    bool quoted = false;
    // In argv[0], quotes group portions of the executable path and
    // backslashes are always literal.
    auto& program = args.emplace_back();
    while (pos < command.size() && (quoted || !space(command[pos]))) {
        const auto ch = command[pos++];
        if (ch == u'"') quoted = !quoted;
        else program.push_back(ch);
    }
    while (pos < command.size()) {
        while (pos < command.size() && space(command[pos])) ++pos;
        if (pos == command.size()) break;
        auto& arg = args.emplace_back();
        quoted = false;
        while (pos < command.size() && (quoted || !space(command[pos]))) {
            std::size_t slashes = 0;
            while (pos < command.size() && command[pos] == u'\\') { ++pos; ++slashes; }
            if (pos < command.size() && command[pos] == u'"') {
                arg.append(slashes / 2, u'\\');
                ++pos;
                if (slashes & 1) arg.push_back(u'"');
                else if (quoted && pos < command.size() && command[pos] == u'"') {
                    arg.push_back(u'"');
                    ++pos;
                } else quoted = !quoted;
            } else {
                arg.append(slashes, u'\\');
                if (pos < command.size() && (quoted || !space(command[pos]))) arg.push_back(command[pos++]);
            }
        }
    }
    return args;
}

namespace {

using Dword = std::uint32_t;
using Pipe = darwin::Pipe;
using ChildPtr = std::shared_ptr<darwin::Child>;
constexpr Va first_handle = 0x40000, handle_limit = NamedPipes::first;
constexpr Dword inherit = 1, protect_from_close = 2;
constexpr Dword still_active = 259, wait_timeout = 258;
constexpr bool process_service_known(std::string_view name) noexcept {
    switch (name.size()) {
    case 8: return name == "ReadFile";
    case 9: return name == "WriteFile";
    case 10: return name == "CreatePipe";
    case 11: return name == "CloseHandle" || name == "GetFileType" || name == "OpenProcess" || name == "GetThreadId";
    case 12: return name == "GetStdHandle" || name == "SetStdHandle" || name == "ResumeThread" || name == "GetProcessId";
    case 13: return name == "PeekNamedPipe";
    case 14: return name == "CreateProcessW" || name == "CreateProcessA" || name == "IsProcessInJob" ||
                    name == "IsWow64Process" || name == "OpenJobObjectA" || name == "OpenJobObjectW";
    case 15: return name == "DuplicateHandle" || name == "GetStartupInfoW" || name == "GetStartupInfoA" ||
                    name == "GetProcessTimes" || name == "IsWow64Process2";
    case 16: return name == "GetNamedPipeInfo" || name == "TerminateProcess" || name == "CreateJobObjectA" ||
                    name == "CreateJobObjectW";
    case 17: return name == "GetExitCodeThread" || name == "WaitForDebugEvent" || name == "DebugBreakProcess";
    case 18: return name == "GetExitCodeProcess" || name == "TerminateJobObject" || name == "DebugActiveProcess" ||
                    name == "ContinueDebugEvent";
    case 19: return name == "WaitForSingleObject" || name == "WaitForDebugEventEx";
    case 20: return name == "GetHandleInformation" || name == "SetHandleInformation" || name == "GetProcessIdOfThread";
    case 21: return name == "WaitForSingleObjectEx";
    case 22: return name == "NtQueryInformationFile" || name == "DebugActiveProcessStop";
    case 23: return name == "SetNamedPipeHandleState" || name == "SetInformationJobObject";
    case 24: return name == "GetNamedPipeHandleStateW" || name == "GetNamedPipeHandleStateA" ||
                    name == "AssignProcessToJobObject";
    case 25: return name == "QueryInformationJobObject" || name == "DebugSetProcessKillOnExit";
    case 26: return name == "CheckRemoteDebuggerPresent";
    case 28: return name == "NtQueryVolumeInformationFile";
    default: return false;
    }
}

static_assert([] {
    constexpr std::string_view expected[]{
        "GetStdHandle","SetStdHandle","OpenProcess","IsWow64Process","IsWow64Process2","ResumeThread",
        "CreateJobObjectA","CreateJobObjectW","OpenJobObjectA","OpenJobObjectW",
        "SetInformationJobObject","QueryInformationJobObject",
        "AssignProcessToJobObject","IsProcessInJob","TerminateJobObject","TerminateProcess",
        "DuplicateHandle","CreateProcessW","CreateProcessA","CreatePipe","PeekNamedPipe","GetHandleInformation",
        "SetHandleInformation","GetExitCodeProcess","GetExitCodeThread","GetProcessId","GetThreadId","GetProcessIdOfThread",
        "GetStartupInfoW","GetStartupInfoA","GetProcessTimes","WaitForSingleObject","WaitForSingleObjectEx",
        "CloseHandle","ReadFile","WriteFile","GetFileType",
        "GetNamedPipeInfo","SetNamedPipeHandleState","GetNamedPipeHandleStateW","GetNamedPipeHandleStateA",
        "NtQueryInformationFile","NtQueryVolumeInformationFile",
        "WaitForDebugEvent","WaitForDebugEventEx","ContinueDebugEvent","DebugActiveProcess",
        "DebugActiveProcessStop","DebugSetProcessKillOnExit","DebugBreakProcess","CheckRemoteDebuggerPresent"
    };
    for (auto n : expected) if (!process_service_known(n)) return false;
    return true;
}());

// Process-level debugging. Each debuggee is a direct child in its own
// runner, so the events are those this runner observes: process creation,
// the initial breakpoint, DebugBreakProcess and process exit. The child is
// held at its start gate until the debugger continues the breakpoint.
// Memory, thread context, module and exception events of the child are not
// visible across runners.
struct DebugEvent {
    std::uint32_t code{}, pid{}, tid{};
    std::array<std::byte,160> info{};
    darwin::Child* release{};          // start gate to open on continue
    std::vector<Va> handles{};         // closed on continue (EXIT_PROCESS)
};

struct DebugState {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<DebugEvent> queue;
    std::vector<DebugEvent> delivered;  // awaiting ContinueDebugEvent
    struct Debuggee { std::shared_ptr<darwin::Child> child; Va process{}, thread{}; };
    std::map<std::uint32_t, Debuggee> debuggees;
    bool kill_on_exit{true};

    void push(DebugEvent event) {
        queue.push_back(std::move(event));
        changed.notify_all();
    }
    void exited(std::uint32_t pid, std::uint32_t code) {
        std::lock_guard lock(mutex);
        const auto it = debuggees.find(pid);
        if (it == debuggees.end()) return;
        DebugEvent event{5, pid, pid + 1};       // EXIT_PROCESS_DEBUG_EVENT
        std::memcpy(event.info.data(), &code, 4);
        event.handles = {it->second.process, it->second.thread};
        push(std::move(event));
    }
};

struct Object {
    Pipe::Ptr pipe;
    ChildPtr child;
    Dword flags;
    bool thread{};
    int stream{-1};
    Dword access{UINT32_MAX};
    std::shared_ptr<Job> job{};
    std::shared_ptr<Console> console{};
    Console::Device device{Console::Device::none};
    Console::ScreenPtr screen{}; // of an output handle
    Dword tid{};                 // of a thread; 0: the first one of the child
    bool process() const { return !thread && !pipe && !job && !console && stream < 0; }
    Dword thread_id() const { return tid ? tid : child->id()+1; }
};

class ProcessHandleTable {
public:
    static constexpr std::size_t capacity = static_cast<std::size_t>(handle_limit - first_handle);

    std::size_t size() const noexcept { return live_count_; }

    Object* find(Va token) noexcept {
        if (token < first_handle || token >= handle_limit) return nullptr;
        const auto idx = static_cast<std::size_t>(token - first_handle);
        return idx < slots_.size() && slots_[idx].has_value() ? &*slots_[idx] : nullptr;
    }

    const Object* find(Va token) const noexcept {
        if (token < first_handle || token >= handle_limit) return nullptr;
        const auto idx = static_cast<std::size_t>(token - first_handle);
        return idx < slots_.size() && slots_[idx].has_value() ? &*slots_[idx] : nullptr;
    }

    Va insert(Object object, Va exact = 0) {
        if (exact) {
            if (exact < first_handle || exact >= handle_limit) throw FileError(6,"handle value in use");
            const auto idx = static_cast<std::size_t>(exact - first_handle);
            if (idx >= slots_.size()) slots_.resize(idx + 1);
            if (slots_[idx].has_value()) throw FileError(6,"handle value in use");
            if (object.flags & inherit) ++inheritable_count_;
            slots_[idx].emplace(std::move(object));
            ++live_count_;
            return exact;
        }
        if (live_count_ >= capacity) throw FileError(4,"process handle table full");
        for (;;) {
            const auto token = next_++;
            if (next_ == handle_limit) next_ = first_handle;
            const auto idx = static_cast<std::size_t>(token - first_handle);
            if (idx >= slots_.size()) slots_.resize(idx + 1);
            if (!slots_[idx].has_value()) {
                if (object.flags & inherit) ++inheritable_count_;
                slots_[idx].emplace(std::move(object));
                ++live_count_;
                return token;
            }
        }
    }

    void erase(Va token) noexcept {
        if (token < first_handle || token >= handle_limit) return;
        const auto idx = static_cast<std::size_t>(token - first_handle);
        if (idx >= slots_.size() || !slots_[idx].has_value()) return;
        if (slots_[idx]->flags & inherit) --inheritable_count_;
        slots_[idx].reset();
        --live_count_;
    }

    void set_flags(Va token, Dword mask, Dword value) noexcept {
        if (auto* obj = find(token)) {
            const bool had = (obj->flags & inherit) != 0;
            obj->flags = (obj->flags & ~mask) | (value & mask);
            const bool has = (obj->flags & inherit) != 0;
            if (had != has) inheritable_count_ += has ? 1 : ~std::size_t{0};
        }
    }

    void erase_console(const Console* target) noexcept {
        for (auto& slot : slots_) {
            if (slot && slot->console.get() == target) {
                if (slot->flags & inherit) --inheritable_count_;
                slot.reset();
                --live_count_;
            }
        }
    }

    void append_inheritable(std::vector<Va>& out) const {
        if (!inheritable_count_) return;
        out.reserve(out.size() + inheritable_count_);
        for (std::size_t i = 0; i < slots_.size(); ++i)
            if (slots_[i] && (slots_[i]->flags & inherit)) out.push_back(first_handle + i);
    }

    void clear() noexcept {
        slots_.clear();
        live_count_ = 0;
        inheritable_count_ = 0;
    }

private:
    std::vector<std::optional<Object>> slots_;
    std::size_t live_count_{};
    std::size_t inheritable_count_{};
    Va next_{first_handle};
};

void check_buffer(Memory& memory, Va address, Va length, unsigned access = Write) {
    if (!length) return;
    if (!address || length > UINT64_MAX - address) throw FileError(998, "invalid process buffer");
    // Probe only. Pipe and standard-stream transfers still copy through
    // private storage, never retaining a guest pointer over blocking I/O.
    if (direct_span(memory,address,length,access == Read ? fast_read : fast_write)) return;
    for (Va p = address; p < address + length; p += page_size - (p & (page_size - 1)))
        if ((memory.rights(p) & (access | Guard)) != access) throw FileError(998, "process buffer protection");
}

Dword inheritance(Memory& memory, Va attributes) {
    if (!attributes) return 0;
    if (memory.read<Dword>(attributes) < 24) throw FileError(87, "invalid SECURITY_ATTRIBUTES");
    if (memory.read<Va>(attributes + 8)) throw FileError(50, "custom security descriptors unsupported");
    return memory.read<Dword>(attributes + 16) ? inherit : 0;
}

struct LaunchImage {
    std::uint16_t subsystem{}; // 2 has windows, 3 a console
    Va base{}, entry{};        // for CREATE_PROCESS_DEBUG_EVENT
};

LaunchImage check_image(File& file) {
    // Reject non-AMD64 launch requests before creating another process.
    // The child's normal PE loader validates the full image and dependencies.
    // Read 512 bytes once so normal PE headers avoid a second read_at syscall.
    constexpr std::size_t optional = 24;
    constexpr std::size_t pe_need = optional + 68 + 2;
    std::array<unsigned char, 512> initial{};
    const auto got = file.read_at(initial.data(), initial.size(), 0);
    if (got < 64 || initial[0] != 'M' || initial[1] != 'Z')
        throw FileError(193, "invalid DOS header");
    Dword offset{};
    std::memcpy(&offset, initial.data() + 60, sizeof(offset));
    std::array<unsigned char, pe_need> pe_buf{};
    const unsigned char* pe = nullptr;
    std::size_t size = 0;
    if (offset <= got && got - offset >= pe_need) {
        pe = initial.data() + offset;
        size = pe_need;
    } else {
        size = file.read_at(pe_buf.data(), pe_buf.size(), offset);
        pe = pe_buf.data();
    }
    if (size < optional + 2 || std::memcmp(pe, "PE\0\0", 4))
        throw FileError(193, "invalid PE signature");
    if (pe[4] != 0x64 || pe[5] != 0x86) throw FileError(216, "expected AMD64 executable");
    if (pe[24] != 0x0b || pe[25] != 0x02 || !(pe[22] & 2) || (pe[23] & 0x20))
        throw FileError(193, "expected PE32+ executable");
    LaunchImage result;
    std::memcpy(&result.subsystem, pe + optional + 68, sizeof(result.subsystem));
    if (size >= optional + 48) {
        Dword entry{};
        std::memcpy(&entry, pe + optional + 16, sizeof(entry));
        std::memcpy(&result.base, pe + optional + 24, sizeof(result.base));
        if (entry) result.entry = result.base + entry;
    }
    return result;
}

Va stream_information(std::string_view name, Call& call, unsigned type, bool reader, Dword access,
                      const Pipe::Ptr& pipe = {}) {
    constexpr Dword bad_class = 0xc0000003u, bad_length = 0xc0000004u, bad_address = 0xc0000005u;
    auto finish = [&](Dword code, Dword size = 0) -> Va {
        call.memory.write(call.arg(1),std::array<Va,2>{code,size});
        return code;
    };
    try {
        const auto kind = Dword(call.arg(4));
        std::array<Dword,10> result{};
        Dword length = 4;
        if (name == "NtQueryVolumeInformationFile") {
            if (kind != 4) return finish(bad_class);
            // FileFsDeviceInformation. FILE_DEVICE_NAMED_PIPE, DISK, CONSOLE.
            result[0] = type == 3 ? 0x11 : type == 1 ? 7 : 0x50;
            length = 8;
        } else if (kind == 8) { // FileAccessInformation
            result[0] = reader ? 0x120189u : 0x120196u;
            if (!(access & (reader ? 0x90000000u : 0x50000000u))) result[0] &= access;
        } else if (kind == 16) { // FileModeInformation, synchronous non-alertable
            result[0] = 0x20;
        } else if (kind == 23 && type == 3) {
            // FilePipeInformation. ReadMode is byte, CompletionMode is per endpoint.
            result[1] = pipe && pipe->nowait();
            length = 8;
        } else if (kind == 24 && type == 3) {
            // FilePipeLocalInformation describes an anonymous pipe as a
            // single inbound byte stream. Its read end is the server.
            length = sizeof(result);
            if (Dword(call.arg(3)) < length) return finish(bad_length);
            const auto quota = pipe ? pipe->capacity() : 0u;
            Dword available{}, remaining{}, state = 3;
            if (pipe && reader) {
                try { available = Dword(pipe->peek(nullptr,0).second); }
                catch (const FileError& e) {
                    if (e.code != 109) throw;
                    state = 4;
                }
            } else if (pipe) {
                const auto queued = pipe->queued();
                if (queued < quota) remaining = quota - Dword(queued);
            }
            result = {0,0,1,1,quota,available,0,remaining,state,Dword(reader)};
        } else return finish(bad_class);
        if (Dword(call.arg(3)) < length) return finish(bad_length);
        call.memory.write(call.arg(2),result.data(),length);
        return finish(0,length);
    } catch (const MemoryFault&) { return bad_address; }
    catch (const FileError&) { return 0xc0000008u; }
}

inline void write_dword(Memory& m, Va addr, Dword value) {
    if (auto* dst = direct_span(m, addr, sizeof(Dword), fast_write)) std::memcpy(dst, &value, sizeof(Dword));
    else m.write(addr, value);
}

Va write_standard(Call& call, unsigned stream) {
    auto* file = stream == 1 ? stdout : stderr;
    const auto size = Dword(call.arg(2));
    if (call.arg(3)) write_dword(call.memory,call.arg(3),0u);
    check_buffer(call.memory,call.arg(1),size,Read);
    std::array<char,16384> data;
    Dword written = 0;
    while (written < size) {
        const auto part = std::min<std::size_t>(size-written,data.size());
        if (const auto* src = direct_span(call.memory,call.arg(1)+written,part,fast_read))
            std::memcpy(data.data(),src,part);
        else call.memory.read(call.arg(1)+written,data.data(),part);
        const auto n = std::fwrite(data.data(),1,part,file);
        written += Dword(n);
        if (n != part) break;
    }
    if (call.arg(3)) write_dword(call.memory,call.arg(3),written);
    if (written != size || std::fflush(file)) throw FileError(232,"standard output pipe closed");
    return 1;
}

template<std::size_t ChunkSize>
Va transfer_chunked(std::string_view name, Call& call, const Pipe::Ptr& pipe, Cancellation& stop) {
    auto& m = call.memory;
    auto arg = [&](unsigned i) { return call.arg(i); };
    const auto buffer = arg(1);
    const auto bytes = static_cast<Dword>(arg(2));
    std::array<std::byte, ChunkSize> chunk;
    if (name == "PeekNamedPipe") {
        const auto size = std::min<std::size_t>(bytes, chunk.size());
        check_buffer(m, buffer, size);
        const auto [copied, total] = pipe->peek(chunk.data(), size);
        if (copied) {
            if (auto* dst = direct_span(m, buffer, copied, fast_write)) std::memcpy(dst, chunk.data(), copied);
            else m.write(buffer, chunk.data(), copied);
        }
        if (arg(3)) write_dword(m, arg(3), Dword(copied));
        if (arg(4)) write_dword(m, arg(4), Dword(total));
        if (arg(5)) write_dword(m, arg(5), 0u-Dword(copied)); // no messages in a byte pipe
        return 1;
    }
    if (arg(4)) throw FileError(50, "overlapped anonymous pipes unsupported");
    if (!arg(3)) throw FileError(87, "missing pipe byte count");
    write_dword(m, arg(3), 0u);
    const bool reading = name == "ReadFile";
    if (reading != pipe->readable()) throw FileError(5, "wrong pipe direction");
    check_buffer(m, buffer, bytes, reading ? Write : Read);
    if (reading) {
        const auto n = pipe->read(chunk.data(),std::min<std::size_t>(bytes,chunk.size()),stop);
        if (n) {
            if (auto* dst = direct_span(m, buffer, n, fast_write)) std::memcpy(dst, chunk.data(), n);
            else m.write(buffer, chunk.data(), n);
        }
        write_dword(m, arg(3), Dword(n));
    } else {
        for (Dword done = 0; done < bytes;) {
            const auto part = std::min<std::size_t>(bytes - done, chunk.size());
            if (const auto* src = direct_span(m, buffer + done, part, fast_read))
                std::memcpy(chunk.data(), src, part);
            else m.read(buffer + done, chunk.data(), part);
            std::size_t sent{};
            try { sent = pipe->write(chunk.data(),part,stop); }
            catch (const FileError& e) { throw FileError(e.code == 109 ? 232 : e.code,"the reader has gone"); }
            done += Dword(sent);
            write_dword(m, arg(3), done);
            if (sent != part) break;
        }
    }
    return 1;
}

[[gnu::noinline]] Va transfer_large(std::string_view name, Call& call, const Pipe::Ptr& pipe, Cancellation& stop) {
    return transfer_chunked<65536>(name, call, pipe, stop);
}

Va transfer(std::string_view name, Call& call, const Pipe::Ptr& pipe, Cancellation& stop) {
    if (static_cast<Dword>(call.arg(2)) > 4096) return transfer_large(name, call, pipe, stop);
    return transfer_chunked<4096>(name, call, pipe, stop);
}

} // namespace

struct ProcessApi::Impl {
    Files& files;
    std::filesystem::path prefix;
    Mode mode;
    Va limit;
    Environment* environment;
    bool wait_children{}, host_network{}, trace_children{}, instant_audio{};
    std::string controllers;
    std::function<std::string()> network_group;
    std::vector<std::string> d3d_routes;
    std::vector<ChildPtr> supervised;
    NamedPipes named;
    Mailslots mailslots;
    std::shared_ptr<Console> console;
    bool console_subsystem{};
    Cancellation stop;
    std::mutex mutex;
    ProcessHandleTable handles;
    struct ChildTimes {
        const Va created = time::file_time();
        std::atomic<Va> exited{};
        void finish() {
            Va pending{};
            exited.compare_exchange_strong(pending,time::file_time(),std::memory_order_relaxed);
        }
    };
    struct ChildEntry {
        std::weak_ptr<darwin::Child> process;
        std::u16string path;
        std::shared_ptr<ChildTimes> times;
    };
    std::map<Dword, ChildEntry> children;
    std::map<Dword, std::weak_ptr<darwin::Child>> foreign; // processes that others have launched
    Inheritance pass_on;
    std::shared_ptr<darwin::Shared> arena;
    darwin::Identifiers identifiers;
    Pipe::Ptr input = Pipe::inherited_stream(0);
    CompletionPorts* ports;
    std::shared_ptr<Jobs> jobs = std::make_shared<Jobs>(ports);
    bool ended_by_job{}; // TerminateJobObject on a job of this process
    std::unique_ptr<ObjectNames> own_names;
    ObjectNames* names{}; // the process's, once bound
    std::shared_ptr<DebugState> debug = std::make_shared<DebugState>();
    // Guest handle state must never close or modify the runner's file descriptors.
    std::array<std::optional<Dword>,3> standard{inherit,inherit,inherit};
    // The guest can redirect a standard handle, but cannot replace the
    // underlying runner descriptor. Cache only successful fstat results.
    std::array<unsigned,3> standard_types{};
    std::array<Va,3> assigned{0x100,0x101,0x102};
    Va parameters{};
    std::array<Va,2> narrow_startup{}; // title and desktop, for GetStartupInfoA
    std::optional<std::array<Va,13>> narrow_information;

    Impl(Files& files, std::filesystem::path prefix, Mode mode, Va limit, Environment* env, bool wait_children,
         CompletionPorts* ports)
        : files(files), prefix(std::move(prefix)), mode(mode), limit(limit),
          environment(env), wait_children(wait_children), named(ports,files), ports(ports) {
        if (!this->prefix.is_absolute()) this->prefix = std::filesystem::absolute(this->prefix);
    }

    ObjectNames& ensure_names() {
        if (!names) {
            own_names = std::make_unique<ObjectNames>();
            names = own_names.get();
        }
        return *names;
    }

    Va add(Object object, Va exact) {
        return handles.insert(std::move(object), exact);
    }

    ChildPtr process_by_id(Dword id) {
        if (const auto found = children.find(id); found != children.end())
            if (auto child = found->second.process.lock()) return child;
        if (!arena) return nullptr;
        const auto place = arena->find_process(id);
        if (!place) return nullptr;
        std::erase_if(foreign,[](const auto& item) { return item.second.expired(); });
        auto& known = foreign[id];
        if (auto child = known.lock();
            child && child->place().index == place.index && child->place().generation == place.generation) return child;
        auto child = darwin::Child::attach(arena,place,id);
        known = child;
        return child;
    }

    // Both Win32 and NT return four FILETIMEs. CPU usage and the lifetime
    // of processes launched by other runners aren't shared across runners.
    std::array<Va,4> child_times(const ChildPtr& child) const {
        const auto it = children.find(child->id());
        if (child->foreign() || it == children.end()) return {};
        auto& times = *it->second.times;
        // The reaper wakes waiters before running the exit observers.
        if (!times.exited.load(std::memory_order_relaxed) && child->exit_code()) times.finish();
        return {times.created,times.exited.load(std::memory_order_relaxed),0,0};
    }

    std::u16string image_path(const ChildPtr& child) const {
        if (const auto found = children.find(child->id()); found != children.end() && !child->foreign()) return found->second.path;
        if (arena && child->place())
            if (auto status = arena->status(child->place())) return std::move(status->path);
        return {};
    }

    Transfer pass(const Object& object) {
        Transfer out;
        out.access = object.access;
        out.flags = object.flags;
        const auto kind = [&](Transfer::Kind value) { out.kind = value; };
        if (object.pipe) {
            kind(Transfer::Kind::pipe);
            out.put(std::uint8_t(object.pipe->readable()));
            out.put(std::uint8_t(object.pipe->writable()));
            out.put(std::uint8_t(object.pipe->nowait()));
            out.fds.add(object.pipe->copy_descriptor());
        } else if (object.stream >= 0) {
            kind(Transfer::Kind::stream);
            out.put(std::int32_t(object.stream));
            if (object.stream || input) {
                const int fd = object.stream ? fcntl(object.stream,F_DUPFD_CLOEXEC,8) : input->copy_descriptor();
                if (fd < 0) throw FileError(6,"closed host stream");
                out.fds.add(fd);
            }
        } else if (object.console) {
            kind(Transfer::Kind::console);
            out.put(std::uint8_t(object.device == Console::Device::input));
        } else if (object.job) {
            kind(Transfer::Kind::job);
            out.put(object.job->place().first);
            out.put(object.job->place().second);
            out.shared = object.job->place();
        } else if (object.thread) {
            kind(Transfer::Kind::thread);
            out.put(object.child->id());
            out.put(object.thread_id());
        } else {
            kind(Transfer::Kind::process);
            out.put(object.child ? object.child->id() : current_id());
        }
        return out;
    }

    Va receive(Transfer& from, Dword access, Dword flags, Va exact) {
        Transfer::Reader in(from);
        Object object{};
        object.access = access;
        object.flags = flags;
        const auto process = [&](Dword id) {
            if (id == current_id()) return;
            object.child = process_by_id(id);
            if (!object.child) throw FileError(87,"process has ended");
        };
        switch (from.kind) {
        case Transfer::Kind::pipe: {
            const bool readable = in.next<std::uint8_t>(), writable = in.next<std::uint8_t>(), nowait = in.next<std::uint8_t>();
            const int fd = from.fds.take(0);
            if (fd < 0) throw FileError(6,"missing pipe");
            object.pipe = Pipe::adopt(fd,readable,writable);
            object.pipe->nowait(nowait);
            break;
        }
        case Transfer::Kind::stream: {
            const auto index = in.next<std::int32_t>();
            if (index < 0 || index > 2) throw FileError(6,"not a stream");
            struct stat info{};
            if (from.fds.size() && !fstat(from.fds[0],&info) && S_ISSOCK(info.st_mode))
                object.pipe = Pipe::adopt(from.fds.take(0),!index,index != 0);
            else object.stream = index; // the terminal or null device of the whole launch tree
            break;
        }
        case Transfer::Kind::console: {
            if (!console) console = std::make_shared<Console>();
            object.console = console;
            object.device = in.next<std::uint8_t>() ? Console::Device::input : Console::Device::output;
            if (object.device == Console::Device::output) object.screen = console->active_screen();
            break;
        }
        case Transfer::Kind::job: {
            const auto index = in.next<Dword>();
            object.job = jobs->adopt(index,in.next<Dword>());
            if (!object.job) throw FileError(6,"job has ended");
            break;
        }
        case Transfer::Kind::process: process(in.next<Dword>()); break;
        case Transfer::Kind::thread:
            process(in.next<Dword>());
            object.thread = true;
            object.tid = in.next<Dword>();
            break;
        default: throw FileError(50,"handle of this kind stays in its process");
        }
        return add(std::move(object),exact);
    }

    Va add(Object object) {
        return handles.insert(std::move(object));
    }

    Object& get(Va token) {
        auto* obj = handles.find(token);
        if (!obj) throw FileError(6, "invalid process handle");
        return *obj;
    }

    Streams file_streams;

    // What a child gets for one of its standard handles. Windows copies the
    // value without looking at it, so a handle that the child cannot use
    // never fails CreateProcess: the child's own I/O fails or finds nothing.
    darwin::Redirect redirect(Va token, unsigned index, bool inherits) {
        const bool in = index == 0;
        if (!token || token == UINT64_MAX || !inherits) return {};
        if (token >= 0x100 && token <= 0x102) {
            if (!(standard[token - 0x100].value_or(0) & inherit) || (token == 0x100) != in || (in && !input)) return {};
            return {{}, static_cast<int>(token - 0x100), {}};
        }
        if (NamedPipes::owns(token)) {
            try { return {named.redirect(token,in), -1, {}}; }
            catch (const FileError&) { return {}; }
        }
        const auto* object = handles.find(token);
        if (!object) return {{}, -1, file_streams ? file_streams(token,in) : nullptr};
        if (!(object->flags & inherit) || !(object->access & (in ? 0x90000001u : 0x50000006u))) return {};
        if (object->stream >= 0)
            return (object->stream == 0) == in && (!in || input) ? darwin::Redirect{{}, object->stream, {}} : darwin::Redirect{};
        if (!object->pipe || object->pipe->readable() != in) return {};
        return {object->pipe, -1, {}};
    }

    Va standard_token(Memory& memory, unsigned index) const {
        return parameters ? memory.read<Va>(parameters+0x20+8*index) : assigned[index];
    }

    Va standard_api(Call& call, bool set) {
        const auto index = 0u-Dword(call.arg(0))-10;
        if (index >= assigned.size()) throw FileError(6,"unknown standard stream");
        if (!set) return standard_token(call.memory,index);
        // The Windows process parameters hold the value verbatim. It is
        // validated by the consumer, and replacing it closes neither handle.
        const auto token = call.arg(1);
        if (parameters) call.memory.write(parameters+0x20+8*index,token);
        assigned[index] = token;
        return 1;
    }

    void set_standard(Memory& memory, const std::array<Va,3>& tokens) {
        if (parameters) memory.write(parameters+0x20,tokens);
        assigned = tokens;
    }

    Va console_settings(std::unique_lock<std::mutex>& lock, std::string_view name, Call& call) {
        if (name == "AllocConsole") {
            if (console) throw FileError(5,"guest already has a console");
            auto session = std::make_shared<Console>();
            std::array<Va,3> tokens{};
            try {
                for (unsigned i=0; i<tokens.size(); ++i) {
                    Object item{};
                    item.flags = inherit;
                    item.console = session;
                    item.device = i ? Console::Device::output : Console::Device::input;
                    if (i) item.screen = session->active_screen();
                    tokens[i] = add(std::move(item));
                }
                set_standard(call.memory,tokens);
            } catch (...) {
                for (auto handle : tokens) if (handle) handles.erase(handle);
                throw;
            }
            console = std::move(session);
            return 1;
        }
        if (name == "FreeConsole") {
            if (!console) return 1;
            std::array<Va,3> tokens{};
            for (unsigned i=0; i<tokens.size(); ++i) {
                const auto token = standard_token(call.memory,i);
                const auto* obj = handles.find(token);
                if (!obj || obj->console != console) tokens[i] = token;
            }
            set_standard(call.memory,tokens);
            handles.erase_console(console.get());
            auto session = std::move(console);
            lock.unlock();
            session->detach();
            return 1;
        }
        auto session = console;
        if (!session) throw FileError(6,"guest has no console");
        if (name == "CreateConsoleScreenBuffer") {
            Object item{};
            item.console = session;
            item.device = Console::Device::output;
            item.screen = session->create_screen(call);
            item.flags = inheritance(call.memory,call.arg(2));
            item.access = Dword(call.arg(0));
            return add(std::move(item));
        }
        lock.unlock();
        return session->settings(name,call);
    }

    std::optional<Va> open_console(Call& call, bool wide) {
        const auto device = Console::device(call,wide);
        if (device == Console::Device::none) return std::nullopt;
        if (!console && console_subsystem) console = std::make_shared<Console>();
        if (!console) throw FileError(6,"guest has no console");
        // A console always exists, so every way to create or open it means the
        // same: freopen passes OPEN_ALWAYS or CREATE_ALWAYS.
        if (const auto how = Dword(call.arg(4)); how < 1 || how > 4) throw FileError(87,"invalid console disposition");
        Object item{};
        item.console = console;
        item.device = device;
        if (device == Console::Device::output) item.screen = console->active_screen();
        item.flags = inheritance(call.memory,call.arg(3));
        item.access = Dword(call.arg(1));
        return add(std::move(item));
    }

    Va open_process(Call& call) {
        const auto id = Dword(call.arg(2));
        Object object{};
        if (id != current_id() && !(object.child = process_by_id(id))) throw FileError(87,"unknown guest process");
        constexpr Dword all = 0x001fffff;
        const auto requested = Dword(call.arg(0));
        if (requested & ~(all | 0xf2000000u)) throw FileError(5,"unsupported process access");
        object.flags = call.arg(1) ? inherit : 0;
        object.access = requested & all;
        if (requested & 0x12000000u) object.access |= all; // GENERIC_ALL or MAXIMUM_ALLOWED
        if (requested & 0x80000000u) object.access |= 0x20410; // query, VM read, read control
        if (requested & 0x40000000u) object.access |= 0x20beau;
        if (requested & 0x20000000u) object.access |= 0x120000;
        if (object.access & 0x400) object.access |= 0x1000;
        return add(std::move(object));
    }

    std::optional<Va> duplicate(Call& call) {
        const auto token = call.arg(1), target = call.arg(2);
        const auto options = Dword(call.arg(6));
        const auto standard_handle = token >= 0x100 && token <= 0x102;
        if (!standard_handle && token != UINT64_MAX && (token < first_handle || token >= handle_limit))
            return std::nullopt;
        auto local = [&](Va value) {
            if (value == UINT64_MAX) return true;
            const auto& item = get(value);
            return !item.child && !item.pipe && !item.job && !item.console && item.stream < 0 && (item.access & 0x40);
        };
        if (!local(call.arg(0))) throw FileError(6,"nonlocal source process");
        Object source{};
        if (standard_handle) {
            const auto index = unsigned(token - 0x100);
            if (!standard[index]) throw FileError(6,"closed standard handle");
            source.stream = int(index);
            source.flags = *standard[index];
        } else if (token != UINT64_MAX) source = get(token);
        if ((options & 1) && token != UINT64_MAX) {
            if (source.flags & protect_from_close) throw FileError(6,"protected handle");
            if (standard_handle) standard[token-0x100].reset();
            else handles.erase(token);
        }
        if (options & ~3u) throw FileError(87,"invalid duplicate options");
        if (!target && (options & 1)) return 1;
        if (!local(target)) throw FileError(6,"nonlocal target process");
        if (!(options & 2)) {
            const auto desired = Dword(call.arg(4));
            if (desired & ~source.access) throw FileError(5,"handle access escalation");
            source.access = desired;
        }
        if (!call.arg(3)) throw FileError(87,"missing duplicate output");
        source.flags = Dword(call.arg(5)) ? inherit : 0;
        const auto copy = add(std::move(source));
        try { call.memory.write(call.arg(3),copy); }
        catch (...) { handles.erase(copy); throw; }
        return 1;
    }

    std::shared_ptr<Job> new_job(const std::u16string& path) {
        auto job = jobs->create(path);
        if (!path.empty()) ensure_names().insert(path,ObjectType::Job,job);
        return job;
    }

    Va job_api(std::string_view name, Call& call) {
        const auto token = call.arg(0);
        auto& m = call.memory;
        auto find_name = [&](Va address) {
            const auto text = name.ends_with('W') ? call.wide(address) : utf16(call.narrow(address));
            auto found = ensure_names().find_win32(text);
            if (found.status) throw FileError(ObjectNames::win32_error(found.status),"job name");
            if (found.type != ObjectType::None && found.type != ObjectType::Job) throw FileError(6,"not a job");
            return found;
        };
        if (name.starts_with("CreateJobObject") || name.starts_with("OpenJobObject")) {
            const bool open = name.starts_with("OpenJobObject");
            Object object{};
            if (open) {
                object.access = Dword(call.arg(0)) & 0x1f001fu;
                if (Dword(call.arg(0)) & 0x12000000u) object.access = UINT32_MAX;
                object.flags = call.arg(1) ? inherit : 0;
                if (!call.arg(2)) throw FileError(87,"missing job name");
                const auto found = find_name(call.arg(2));
                if (!found.object) throw FileError(2,"no such job");
                object.job = std::static_pointer_cast<Job>(found.object);
                return add(std::move(object));
            }
            // Some callers pass a zero-initialized SECURITY_ATTRIBUTES
            // instead of nullptr for the default, non-inheritable job.
            if (token && (m.read<Dword>(token) || m.read<Va>(token+8) || m.read<Dword>(token+16)))
                object.flags = inheritance(m,token);
            std::u16string path;
            if (call.arg(1)) {
                const auto found = find_name(call.arg(1));
                path = found.path;
                object.job = std::static_pointer_cast<Job>(found.object);
            }
            const bool existed = object.job != nullptr;
            if (!existed) object.job = new_job(path);
            const auto handle = add(std::move(object));
            call.error(existed ? 183 : 0); // ERROR_ALREADY_EXISTS
            return handle;
        }
        auto as_job = [&](Va handle, Dword access) -> std::shared_ptr<Job> {
            auto& target = get(handle);
            if (!target.job) throw FileError(6,"not a job");
            if ((target.access & access) != access) throw FileError(5,"insufficient job access");
            return target.job;
        };
        auto as_process = [&](Va handle, Dword access) -> ChildPtr { // null: this process
            if (handle == UINT64_MAX) return {};
            const auto& item = get(handle);
            if (!item.process()) throw FileError(6,"not a process");
            if ((item.access & access) != access) throw FileError(5,"insufficient process access");
            return item.child;
        };
        const auto place = [&](const ChildPtr& child) {
            if (child) return child->place();
            return arena ? darwin::Shared::Ref{arena->self(),arena->process(arena->self()).generation} : darwin::Shared::Ref{};
        };
        if (name == "IsProcessInJob") {
            const auto process = place(as_process(token,0x1000));
            const auto target = call.arg(1);
            const bool match = target ? as_job(target,4)->contains(process) : jobs->in_job(process);
            m.write(call.arg(2),Dword(match));
            return 1;
        }
        if (name == "TerminateProcess") {
            const auto child = as_process(token,1);
            if (!child || !child->terminate(Dword(call.arg(1)))) throw FileError(5,"process not active");
            return 1;
        }
        if (name == "TerminateJobObject") {
            ended_by_job = as_job(token,8)->terminate(Dword(call.arg(1)));
            return 1;
        }
        if (name == "AssignProcessToJobObject") {
            const auto job = as_job(token,1);
            const auto child = as_process(call.arg(1),0x101);
            if (child && child->exit_code()) throw FileError(5,"process has exited");
            job->assign(place(child));
            return 1;
        }
        const bool query = name == "QueryInformationJobObject";
        // A null job handle in a query names the caller's job.
        std::shared_ptr<Job> job;
        if (query && !token) {
            job = jobs->own();
            if (!job) throw FileError(6,"process is not in a job");
        } else job = as_job(token,query ? 4 : 2);
        const auto kind = Dword(call.arg(1)), size = Dword(call.arg(3));
        if (query) return job->query(m,kind,call.arg(2),size,call.arg(4));
        return job->set(m,kind,call.arg(2),size);
    }

    // PROC_THREAD_ATTRIBUTE_JOB_LIST: the jobs a new child joins besides this process's.
    darwin::Shared::JobList listed_jobs(Call& call) {
        darwin::Shared::JobList result;
        const auto list = startup_attribute(call,0x2000d);
        for (Va offset = 0; list && offset+8 <= list->second; offset += 8) {
            const auto& target = get(call.memory.read<Va>(list->first+offset));
            if (!target.job) throw FileError(6,"not a job");
            if (!(target.access & 1)) throw FileError(5,"insufficient job access");
            result.push_back(target.job->place());
        }
        return result;
    }

    // Starts debugging a direct child. `gate` holds its start until the
    // debugger continues the initial breakpoint.
    void debug_attach(const ChildPtr& child, Dword pid, Va base, Va entry, bool gate) {
        auto& state = *debug;
        std::lock_guard lock(state.mutex);
        if (state.debuggees.contains(pid)) throw FileError(5,"process is already being debugged");
        constexpr Dword all = 0x001fffff;
        Object process{{}, child, 0};
        process.access = all;
        Object thread{{}, child, 0, true};
        thread.access = all;
        const auto process_handle = add(std::move(process));
        const auto thread_handle = add(std::move(thread));
        state.debuggees[pid] = {child, process_handle, thread_handle};
        // CREATE_PROCESS_DEBUG_INFO: hFile, hProcess, hThread, lpBaseOfImage,
        // debug info offset and size, TLS base, start address, image name, fUnicode.
        DebugEvent created{3, pid, pid + 1};
        std::array<Va,8> info{0, process_handle, thread_handle, base, 0, 0, entry, 0};
        std::memcpy(created.info.data(), info.data(), sizeof(info));
        const std::uint16_t unicode = 1;
        std::memcpy(created.info.data() + 64, &unicode, 2);
        state.push(std::move(created));
        state.push(breakpoint(pid, gate ? child.get() : nullptr));
        child->on_exit([weak = std::weak_ptr(debug), pid](Dword code) {
            if (auto shared = weak.lock()) shared->exited(pid, code);
        });
    }

    static DebugEvent breakpoint(Dword pid, darwin::Child* release) {
        // EXCEPTION_DEBUG_INFO: a first-chance EXCEPTION_BREAKPOINT record.
        DebugEvent event{1, pid, pid + 1};
        const Dword code = 0x80000003u, first_chance = 1;
        std::memcpy(event.info.data(), &code, 4);
        std::memcpy(event.info.data() + 152, &first_chance, 4);
        event.release = release;
        return event;
    }

    Va debug_api(std::unique_lock<std::mutex>& lock, std::string_view name, Call& call) {
        auto& state = *debug;
        auto& m = call.memory;
        if (name == "DebugSetProcessKillOnExit") {
            std::lock_guard guard(state.mutex);
            state.kill_on_exit = call.arg(0) != 0;
            return 1;
        }
        if (name == "CheckRemoteDebuggerPresent") {
            if (!call.arg(1)) throw FileError(87,"missing result");
            Dword present{};
            if (call.arg(0) != UINT64_MAX) {
                const auto& item = get(call.arg(0));
                if (!item.child || item.thread) throw FileError(6,"not a process");
                std::lock_guard guard(state.mutex);
                present = state.debuggees.contains(item.child->id());
            }
            m.write(call.arg(1),present);
            return 1;
        }
        if (name == "DebugBreakProcess") {
            const auto& item = get(call.arg(0));
            if (!item.child || item.thread) throw FileError(6,"not a process");
            const auto pid = item.child->id();
            std::lock_guard guard(state.mutex);
            // Without a debugger the injected breakpoint ends the process.
            if (!state.debuggees.contains(pid)) item.child->terminate(0x80000003u);
            else state.push(breakpoint(pid, nullptr));
            return 1;
        }
        if (name == "DebugActiveProcess") {
            const auto pid = Dword(call.arg(0));
            if (pid == current_id()) throw FileError(5,"a process cannot debug itself");
            const auto child = process_by_id(pid);
            if (!child) throw FileError(87,"unknown process");
            if (child->exit_code()) throw FileError(5,"process has exited");
            debug_attach(child, pid, 0, 0, false);
            return 1;
        }
        if (name == "DebugActiveProcessStop") {
            const auto pid = Dword(call.arg(0));
            std::vector<Va> closing;
            {
                std::lock_guard guard(state.mutex);
                const auto it = state.debuggees.find(pid);
                if (it == state.debuggees.end()) throw FileError(87,"process is not being debugged");
                closing = {it->second.process, it->second.thread};
                auto drop = [&](DebugEvent& event) {
                    if (event.pid != pid) return false;
                    if (event.release) { try { event.release->resume_primary(); } catch (const FileError&) {} }
                    return true;
                };
                std::erase_if(state.queue, drop);
                std::erase_if(state.delivered, drop);
                state.debuggees.erase(it);
            }
            for (auto handle : closing) handles.erase(handle);
            return 1;
        }
        if (name == "ContinueDebugEvent") {
            const auto pid = Dword(call.arg(0)), tid = Dword(call.arg(1)), status = Dword(call.arg(2));
            if (status != 0x00010002u && status != 0x80010001u && status != 0x00010001u && status != 0x40010001u)
                throw FileError(87,"invalid continue status");
            DebugEvent event;
            {
                std::lock_guard guard(state.mutex);
                const auto it = std::ranges::find_if(state.delivered, [&](const DebugEvent& e) {
                    return e.pid == pid && e.tid == tid;
                });
                if (it == state.delivered.end()) throw FileError(87,"no pending debug event");
                event = std::move(*it);
                state.delivered.erase(it);
                if (event.code == 5) state.debuggees.erase(pid);
            }
            if (event.release) { try { event.release->resume_primary(); } catch (const FileError&) {} }
            for (auto handle : event.handles) handles.erase(handle);
            return 1;
        }
        // WaitForDebugEvent(Ex): (DEBUG_EVENT*, milliseconds).
        const auto output = call.arg(0);
        const auto timeout = Dword(call.arg(1));
        if (!output) throw FileError(998,"missing debug event");
        m.check_write(output, 176);
        lock.unlock();
        DebugEvent event;
        {
            std::unique_lock guard(state.mutex);
            if (state.queue.empty() && state.debuggees.empty()) throw FileError(6,"no debug object");
            Cancellation::Wake interrupt(stop,[&state] {
                std::lock_guard inner(state.mutex);
                state.changed.notify_all();
            });
            auto ready = [&] { return !state.queue.empty() || stop.stop_requested(); };
            if (timeout == UINT32_MAX) state.changed.wait(guard, ready);
            else state.changed.wait_for(guard, std::chrono::milliseconds(timeout), ready);
            if (state.queue.empty()) throw FileError(stop.stop_requested() ? 995 : 121, "no debug event");
            event = state.queue.front();
            state.queue.pop_front();
            state.delivered.push_back(event);
        }
        std::array<std::byte,176> bytes{};
        std::memcpy(bytes.data(), &event.code, 4);
        std::memcpy(bytes.data() + 4, &event.pid, 4);
        std::memcpy(bytes.data() + 8, &event.tid, 4);
        std::memcpy(bytes.data() + 16, event.info.data(), event.info.size());
        m.write(output, bytes.data(), bytes.size());
        return 1;
    }

    Va create_pipe(Call& call) {
        auto& m = call.memory;
        const auto reader = call.arg(0), writer = call.arg(1);
        check_buffer(m, reader, sizeof(Va));
        check_buffer(m, writer, sizeof(Va));
        if (reader < writer + sizeof(Va) && writer < reader + sizeof(Va))
            throw FileError(87, "overlapping pipe handle outputs");
        auto flags = inheritance(m, call.arg(2));
        auto pair = Pipe::create(Dword(call.arg(3)));
        if (const auto size = Dword(call.arg(3))) pair[0]->asked = pair[1]->asked = size;
        auto a = add({pair[0], {}, flags});
        Va b{};
        try {
            b = add({pair[1], {}, flags});
            m.write(reader, a);
            m.write(writer, b);
        } catch (...) {
            handles.erase(a);
            handles.erase(b);
            throw;
        }
        return 1;
    }

    // Command lines can be tens of thousands of characters long. Stop at
    // the current page until we know the next one is actually needed.
    template<class T> static std::basic_string<T> launch_string(Memory& m, Va address) {
        std::basic_string<T> result;
        std::array<T,page_size/sizeof(T)> block;
        while (result.size() < 32768) {
            const auto left = (page_size-address%page_size)/sizeof(T);
            const auto chunk = result.empty() ? 128u : block.size();
            const auto n = std::min({chunk,32768-result.size(),std::max<std::size_t>(left,1)});
            if (const auto* src = address % alignof(T) ? nullptr : reinterpret_cast<const T*>(direct_span(m,address,sizeof(T)*n,fast_read))) {
                const auto* end = std::char_traits<T>::find(src,n,T{});
                result.append(src,end ? static_cast<std::size_t>(end-src) : n);
                if (end) return result;
            } else {
                m.read(address,block.data(),sizeof(T)*n);
                const auto end = std::char_traits<T>::find(block.data(),n,T{});
                result.append(block.data(),end ? end-block.data() : n);
                if (end) return result;
            }
            address += sizeof(T)*n;
        }
        throw std::runtime_error("unterminated guest string");
    }

    static std::u16string launch_text(Memory& m, Va address, bool wide) {
        return wide ? launch_string<char16_t>(m,address) : utf16(launch_string<char>(m,address));
    }

    // The part of a STARTUPINFO that its reader in the child can use.
    darwin::StartupFields startup_fields(Memory& m, Va startup, bool wide, const std::u16string& image) {
        darwin::StartupFields fields;
        const auto text = [&](Va address) {
            auto value = launch_text(m,address,wide);
            if (value.size() > 32766) throw FileError(87,"STARTUPINFO text too long");
            return value;
        };
        m.read(startup+32,fields.values.data(),32);
        fields.values[8] = m.read<std::uint16_t>(startup+64);
        const auto data = m.read<Va>(startup+72);
        fields.runtime_data.resize(data ? m.read<std::uint16_t>(startup+66) : 0);
        m.read(data,fields.runtime_data.data(),fields.runtime_data.size());
        const auto title = m.read<Va>(startup+24), desktop = m.read<Va>(startup+16);
        fields.title = title ? text(title) : image;
        // Without a name the child uses its parent's desktop.
        fields.desktop = desktop ? text(desktop) : parameters ? unicode_string(m,parameters+0xc0) : u"";
        return fields;
    }

    static std::u16string unicode_string(Memory& m, Va descriptor) {
        std::u16string text(m.read<std::uint16_t>(descriptor)/2,0);
        if (!text.empty()) m.read(m.read<Va>(descriptor+8),text.data(),2*text.size());
        return text;
    }

    // The value of an attribute in a STARTUPINFOEX list.
    static std::optional<std::pair<Va,Va>> startup_attribute(Call& call, Va wanted) {
        auto& m = call.memory;
        const auto startup = call.arg(8);
        if (!(Dword(call.arg(5)) & 0x80000u) || !startup || m.read<Dword>(startup) < 112) return std::nullopt;
        const auto list = m.read<Va>(startup+104);
        if (!list) return std::nullopt;
        const auto used = m.read<Dword>(list);
        for (Dword i = 0; i < used && i < 64; ++i) {
            const auto entry = list+16+24*Va{i};
            if (m.read<Va>(entry) == wanted) return std::pair{m.read<Va>(entry+8),m.read<Va>(entry+16)};
        }
        return std::nullopt;
    }

    // Called without the lock: the handles belong to all the tables.
    std::vector<darwin::Inherited> inherited(Call& call) {
        const auto list = startup_attribute(call,0x20002); // PROC_THREAD_ATTRIBUTE_HANDLE_LIST
        if (!call.arg(4)) {
            if (list) throw FileError(87,"handle list without inheritance");
            // A console program still gets copies of the standard handles.
            if (!pass_on || !call.arg(8) || call.memory.read<Dword>(call.arg(8)+60) & 0x100) return {};
            std::vector<Va> own;
            for (unsigned i = 0; i < 3; ++i) {
                const auto token = standard_token(call.memory,i);
                if (token && token != UINT64_MAX && (token < 0x100 || token > 0x102)) own.push_back(token);
            }
            return own.empty() ? std::vector<darwin::Inherited>{} : pass_on(&own,true);
        }
        if (!pass_on) return {};
        if (!list) return pass_on(nullptr,false);
        std::vector<Va> only(list->second/8);
        if (!only.empty()) call.memory.read(list->first,only.data(),8*only.size());
        return pass_on(&only,false);
    }

    // The program that a command line names. Without quotes the name may hold
    // spaces, so each longer part is tried in turn. A name without a folder is
    // looked for beside this program, in the current and the system folders
    // and along PATH.
    std::shared_ptr<File> find_program(Memory& m, std::u16string_view command) {
        std::vector<std::u16string> folders;
        std::optional<FileError> failure;
        const auto attempt = [&](const std::u16string& name) -> std::shared_ptr<File> {
            try {
                return files.open(name,0x80000000u,1,3);
            } catch (const FileError& e) {
                // An ordinary open rejects directories. Only distinguish
                // them on access denied, to keep searching later folders.
                if (e.code == 5 && (files.info(name).attributes & 0x10)) {
                    if (!failure) failure.emplace(5,"program name is a folder");
                    return nullptr;
                }
                // A command line that names no possible file names no file.
                if (!failure) failure.emplace(e.code == 123 ? 2 : e.code,"no such program");
                if (e.code != 2 && e.code != 3 && e.code != 123) throw;
            }
            return nullptr;
        };
        const auto look = [&](std::u16string name) -> std::shared_ptr<File> {
            const auto last = name.find_last_of(u"\\/:");
            if (name.find(u'.',last == name.npos ? 0 : last+1) == name.npos) name += u".exe";
            if (last != name.npos) return attempt(name);
            if (folders.empty()) {
                if (parameters)
                    if (const auto own = unicode_string(m,parameters+0x60); own.find(u'\\') != own.npos)
                        folders.push_back(own.substr(0,own.rfind(u'\\')));
                folders.push_back(files.current_directory());
                for (const auto* folder : {uR"(C:\Windows\System32)",uR"(C:\Windows\System)",uR"(C:\Windows)"})
                    folders.emplace_back(folder);
                const auto path = environment ? environment->get(u"PATH").value_or(u"") : std::u16string{};
                for (std::size_t at = 0; at < path.size();) {
                    const auto end = std::min(path.find(u';',at),path.size());
                    auto folder = path.substr(at,end-at);
                    std::erase(folder,u'"');
                    if (!folder.empty()) folders.push_back(std::move(folder));
                    at = end+1;
                }
            }
            for (const auto& folder : folders)
                if (auto file = attempt(folder+u"\\"+name)) return file;
            return nullptr;
        };
        if (command.front() == u'"') {
            const auto end = command.find(u'"',1);
            if (auto file = look(std::u16string(command.substr(1,end == command.npos ? end : end-1)))) return file;
        } else {
            for (std::size_t end = 0; end != command.npos;) {
                end = command.find_first_of(u" \t",end);
                const auto name = command.substr(0,end);
                if (end != command.npos) end = command.find_first_not_of(u" \t",end);
                if (auto file = look(std::u16string(name))) return file;
            }
        }
        throw failure.value_or(FileError(2,"no such program"));
    }

    Va launch(Call& call, bool wide, std::vector<darwin::Inherited> passed) {
        auto& m = call.memory;
        auto arg = [&](unsigned i) { return call.arg(i); };
        auto text = [&](unsigned i) {
            const auto address = arg(i);
            return address ? launch_text(m,address,wide) : std::u16string{};
        };
        auto application = text(0), command = text(1);
        if (arg(0) && application.empty()) throw FileError(3, "empty application name");
        const bool searched = application.empty();
        if (searched && (command.empty() || command[0] == u' ' || command[0] == u'\t'))
            throw FileError(87, "a command line starts with the program");
        if (command.empty()) command = u"\"" + application + u"\"";
        if (command.size() >= 32767) throw FileError(206, "child command too long");
        const auto creation = Dword(arg(5));
        const bool suspended = creation & 4;
        const bool debugged = creation & 3; // DEBUG_PROCESS, DEBUG_ONLY_THIS_PROCESS
        // Accepted without effect: console and process-group placement,
        // default error mode, priority classes and inherited affinity.
        // Protected or packaged creation remains unsupported.
        constexpr Dword accepted = 3u | 0x08000000u | 0x400u | 4u | 0x8u | 0x10u | 0x200u | 0x80000u |
            0x04000000u | 0x01000000u | 0x10000u | 0x20u | 0x40u | 0x80u | 0x4000u | 0x8000u;
        if (creation & ~accepted)
            throw FileError(50, "unsupported child creation flags");
        auto process_flags = inheritance(m, arg(2)), thread_flags = inheritance(m, arg(3));
        const auto startup = arg(8), info = arg(9);
        check_buffer(m, info, 24);
        m.write(info,std::array<Va,3>{});
        // Windows reads the whole STARTUPINFO whatever cb says; only a null pointer fails.
        if (!startup) throw FileError(87, "invalid STARTUPINFO");
        auto cwd = arg(7) ? files.absolute(text(7)) : files.current_directory();
        bool directory{};
        try { directory = files.info(cwd).attributes & 0x10; } catch (const FileError&) {}
        if (!directory) throw FileError(267, "invalid child working directory");

        const auto image = [&] {
            return searched ? find_program(m,command) : files.open(application, 0x80000000u, 1, 3);
        }();
        const auto layout = check_image(*image);
        const bool windows = layout.subsystem != 3;
        const auto job_list = listed_jobs(call);
        const auto image_path = files.final_name(*image);
        std::array<darwin::Redirect, 3> streams{};
        auto fields = startup_fields(m,startup,wide,image_path);
        const bool redirected = fields.values[7] & 0x100;
        const bool inherits = arg(4);
        if (!inherits && (redirected || windows)) passed.clear();
        const bool has_console = console || console_subsystem;
        for (unsigned index = 0; index < streams.size(); ++index) {
            auto& value = fields.standard[index];
            const auto token = redirected ? m.read<Va>(startup + 80 + 8 * index) : standard_token(m,index);
            const auto host = [&] {
                value = 0x100+index;
                streams[index] = redirect(value,index,true);
            };
            const bool own_stream = token >= 0x100 && token <= 0x102;
            // A program that opens a console of its own uses that one.
            if (!redirected && !windows && !(creation & 8) && (creation & 0x10 || (!has_console && !token))) {
                host();
                continue;
            }
            value = inherits ? token : 0;
            if (index == 2) streams[index].standard = 2; // for messages of the runner
            if (!token || token == UINT64_MAX) continue;
            if ((creation & 8 && !redirected) || (windows && own_stream && Pipe::standard_type(unsigned(token-0x100)) == 2)) {
                value = 0;
                continue;
            }
            if (!inherits && (redirected || windows)) continue;
            const auto* object = handles.find(token);
            if (object && object->console) {
                if (windows) value = 0;
                else host();
                continue;
            }
            // An inherited file or pipe is the very same handle in the child,
            // whose end shows once the child closes it. The host's stream
            // would keep it open; there only messages of the runner go.
            const auto same = std::ranges::find(passed,token,&darwin::Inherited::token);
            using Kind = Transfer::Kind;
            if (same != passed.end() && (same->handle.kind == Kind::pipe || same->handle.kind == Kind::file ||
                                         same->handle.kind == Kind::named_pipe)) {
                value = token;
                continue;
            }
            // Any other value is copied as it is, whatever it stands for.
            auto stream = redirect(token,index,inherits || own_stream);
            if (!stream.pipe && !stream.file && stream.standard < 0) continue;
            streams[index] = std::move(stream);
            value = 0x100+index;
        }
        if (handles.size() > handle_limit - first_handle - 2) throw FileError(4, "process handle table full");
        const auto environment_block = arg(6);
        auto block = environment_block ? Environment::read_block(m, environment_block, creation & 0x400u)
                            : environment ? environment->snapshot() : std::u16string(2, 0);
        std::vector<std::string> arguments;
        arguments.reserve(24 + 2*d3d_routes.size());
        arguments.emplace_back("--prefix");
        arguments.push_back(prefix.string());
        arguments.emplace_back("--engine");
        arguments.emplace_back(mode == Mode::Jit ? "jit" : "interp");
        // This is a runner option, independent of CREATE_UNICODE_ENVIRONMENT
        // and handle inheritance. All descendants share the parent's prefix.
        const auto* policy = pass_on.target<Runtime::ChildInheritance>();
        if (mode == Mode::Jit && policy && policy->cache()) arguments.emplace_back("--cache");
        arguments.emplace_back("--limit");
        arguments.push_back(std::to_string(limit));
        arguments.emplace_back("--command-line");
        arguments.push_back(utf8(command));
        arguments.emplace_back("--cwd");
        arguments.push_back(utf8(cwd));
        if (wait_children) arguments.push_back("--wait-children");
        if (trace_children) arguments.push_back("--trace-children");
        if (host_network) {
            arguments.push_back("--network");
            arguments.push_back("host");
        } else if (network_group) {
            arguments.push_back("--network-group");
            arguments.push_back(network_group());
        }
        if (instant_audio) {
            arguments.push_back("--audio");
            arguments.push_back("instant");
        }
        if (!controllers.empty()) {
            arguments.push_back("--controllers");
            arguments.push_back(controllers);
        }
        for (const auto& route : d3d_routes) {
            arguments.push_back("--d3d");
            arguments.push_back(route);
        }
        auto [id,channel] = identifiers.process(files);
        // Another launch tree in this prefix may have the same IDs.
        for (unsigned i = 0; arena && i < 64 && arena->find_process(id); ++i) id = identifiers.process(files).first;
        darwin::Shared::Ref place;
        if (arena) place = arena->reserve(id,current_id(),image_path,creation & 0x01000000u,job_list); // CREATE_BREAKAWAY_FROM_JOB
        struct Reservation {
            darwin::Shared* arena;
            darwin::Shared::Ref place;
            ~Reservation() { if (arena && place) arena->cancel(place); }
        } reservation{arena.get(),place};
        // The child holds its shared objects before this process can let go.
        if (place) for (const auto& item : passed)
            if (const auto& shared = item.handle.shared) arena->lend(shared->first,shared->second,place.index);
        struct Running {
            Jobs& jobs;
            Dword id;
            bool failed{true};
            ~Running() { if (failed) jobs.finished(id); }
        } running{*jobs,id};
        jobs->started(id);
        auto times = std::make_shared<ChildTimes>();
        auto child = darwin::Child::spawn(*image,std::move(arguments),streams,std::move(block),
                                          std::move(fields),id,channel,
                                          suspended || debugged,arena,place,std::move(passed));
        reservation.arena = nullptr;
        running.failed = false;
        child->on_exit([weak = std::weak_ptr(jobs),id,times](Dword) {
            times->finish();
            if (const auto all = weak.lock()) all->finished(id);
        });
        if (!(children.size() & 31)) std::erase_if(children,[](const auto& entry) { return entry.second.process.expired(); });
        Va process{}, thread{};
        try {
            children.emplace(id,ChildEntry{child,image_path,std::move(times)});
            if (wait_children) supervised.push_back(child);
            process = add({{}, child, process_flags});
            thread = add({{}, child, thread_flags, true});
            std::array<Va, 3> out{process, thread, (Va{id+1} << 32) | id};
            m.write(info, out);
            if (debugged) debug_attach(child,id,layout.base,layout.entry,!suspended);
        } catch (...) {
            child->cancel_start();
            children.erase(id);
            if (wait_children && !supervised.empty() && supervised.back()==child) supervised.pop_back();
            handles.erase(process);
            handles.erase(thread);
            throw;
        }
        return 1;
    }

    std::optional<Va> invoke(std::string_view name, Call& call) {
        std::vector<darwin::Inherited> passed;
        if (name.starts_with("CreateProcess")) passed = inherited(call);
        std::unique_lock lock(mutex);
        if (name == "CreateFileW" || name == "CreateFileA") return open_console(call,name.ends_with('W'));
        if (Console::global(name)) return console_settings(lock,name,call);
        if (name == "GetStdHandle" || name == "SetStdHandle") return standard_api(call,name == "SetStdHandle");
        if (name == "OpenProcess") return open_process(call);
        if (name.ends_with("JobObject") || name.find("JobObject") != name.npos ||
            name == "IsProcessInJob" || name == "TerminateProcess") return job_api(name,call);
        if (name == "DuplicateHandle") return duplicate(call);
        if (name.find("Debug") != name.npos) return debug_api(lock,name,call);
        if (name == "CreatePipe") return create_pipe(call);
        if (name == "CreateProcessW" || name == "CreateProcessA") return launch(call, name.ends_with('W'), std::move(passed));
        const auto handle = call.arg(0);
        if (name == "GetProcessTimes") {
            if (handle == UINT64_MAX) return std::nullopt;
            const auto& item = get(handle);
            if (item.thread || item.pipe || item.job || item.console || item.stream >= 0)
                throw FileError(6,"not a process handle");
            if (!(item.access & 0x1400)) throw FileError(5,"missing process query access");
            if (!item.child) return std::nullopt; // real handle to this process
            const auto times = child_times(item.child);
            const std::array outputs{call.arg(1),call.arg(2),call.arg(3),call.arg(4)};
            for (auto address : outputs) call.memory.check_write(address,sizeof(Va));
            for (unsigned i = 0; i < times.size(); ++i) call.memory.write(outputs[i],times[i]);
            return 1;
        }
        if (name=="ResumeThread") { // of a child that has not started; others in child_control.cpp
            if (handle<first_handle || handle>=handle_limit) return std::nullopt;
            const auto& item=get(handle);
            if (!item.thread || !item.child) throw FileError(6,"not a primary thread");
            if (!(item.access&2)) throw FileError(5,"missing thread resume access");
            return item.child->resume_primary();
        }
        if (Console::supports(name) && !get(handle).console)
            throw FileError(6,"handle is not attached to a console");
        if (name == "NtQueryInformationFile" || name == "NtQueryVolumeInformationFile") {
            auto standard_pipe = [&](unsigned index) -> Pipe::Ptr {
                if (!index) return input;
                return call.arg(4)==24 ? Pipe::inherited_stream(index) : nullptr;
            };
            if (handle >= 0x100 && handle <= 0x102) {
                const auto index = unsigned(handle - 0x100);
                if (!standard[index]) return 0xc0000008u;
                return stream_information(name,call,Pipe::standard_type(index),!index,UINT32_MAX,
                                          standard_pipe(index));
            }
            if (handle < first_handle || handle >= handle_limit) return std::nullopt;
            const auto* obj_ptr = handles.find(handle);
            if (!obj_ptr) return 0xc0000008u;
            const auto& object = *obj_ptr;
            if (object.console)
                return stream_information(name,call,2,object.device == Console::Device::input,object.access);
            if (object.stream >= 0)
                return stream_information(name,call,Pipe::standard_type(object.stream),!object.stream,object.access,
                                          standard_pipe(object.stream));
            if (object.pipe)
                return stream_information(name,call,3,object.pipe->readable(),object.access,object.pipe);
            return 0xc0000008u;
        }
        if (name == "GetNamedPipeInfo" || name == "SetNamedPipeHandleState" ||
            name.starts_with("GetNamedPipeHandleState")) {
            int index = -1;
            Dword access = UINT32_MAX;
            Pipe::Ptr pipe;
            if (handle >= 0x100 && handle <= 0x102) {
                index = int(handle - 0x100);
                if (!standard[index]) throw FileError(6,"closed standard handle");
            } else {
                const auto& object = get(handle);
                index = object.stream;
                pipe = object.pipe;
                access = object.access;
            }
            if (index >= 0) {
                if (Pipe::standard_type(index) != 3) throw FileError(6,"not a pipe");
                if (!index) pipe = input;
            } else if (!pipe) throw FileError(6,"not a pipe");
            if (name == "GetNamedPipeInfo") {
                if (!(access & 0x90000081u)) throw FileError(5,"missing pipe attributes");
                if (index > 0) pipe = Pipe::inherited_stream(index);
                const auto server = index >= 0 ? !index : pipe->readable();
                const auto size = pipe ? pipe->asked : 4096u;
                const std::array<Dword,4> values{Dword(server),size,size,1};
                for (unsigned i=1; i<=values.size(); ++i)
                    if (call.arg(i)) call.memory.check_write(call.arg(i),sizeof(Dword));
                for (unsigned i=1; i<=values.size(); ++i)
                    if (call.arg(i)) call.memory.write(call.arg(i),values[i-1]);
                return 1;
            }
            if (name == "SetNamedPipeHandleState") {
                if (!(access & 0x50000100u)) throw FileError(5,"missing write attributes");
                // Local anonymous pipes have byte mode and no network collection settings.
                if (call.arg(2) || call.arg(3)) throw FileError(87,"remote collection on a local pipe");
                if (call.arg(1)) {
                    const auto flags = call.memory.read<Dword>(call.arg(1));
                    if (flags & ~1u) throw FileError(87,"invalid byte pipe mode");
                    if (pipe) pipe->nowait(flags != 0);
                    else if (flags) throw FileError(50,"nonblocking host stdio unavailable");
                }
            } else {
                if (!(access & 0x90000080u)) throw FileError(5,"missing read attributes");
                if (call.arg(3) || call.arg(4) || call.arg(5)) throw FileError(87,"not a remote pipe");
                if (call.arg(1)) call.memory.write(call.arg(1),Dword(pipe && pipe->nowait()));
                if (call.arg(2)) call.memory.write(call.arg(2),Dword(1));
            }
            return 1;
        }
        if (name == "GetStartupInfoA" || name == "GetStartupInfoW") {
            auto& m = call.memory;
            const bool wide = name.ends_with('W');
            if (!parameters) throw FileError(6,"no process parameters");
            std::array<Va,13> startup{104};
            const auto text = [&](Va descriptor, Va narrow) {
                return wide ? m.read<Va>(descriptor+8) : narrow;
            };
            startup[2] = text(parameters+0xc0,narrow_startup[1]);
            startup[3] = text(parameters+0xb0,narrow_startup[0]);
            m.read(parameters+0x88,&startup[4],32);
            startup[8] = m.read<std::uint16_t>(parameters+0xa8) |
                         Va{m.read<std::uint16_t>(parameters+0xe0)} << 16; // RuntimeData: cbReserved2, lpReserved2
            startup[9] = m.read<Va>(parameters+0xe8);
            // Without STARTF_USESTDHANDLES the wide form leaves the members
            // alone, and the narrow one, which keeps its first answer, sets
            // them to INVALID_HANDLE_VALUE.
            if (startup[7]>>32 & 0x100) m.read(parameters+0x20,&startup[10],24);
            else if (wide) {
                m.write(handle,startup.data(),80);
                return 0;
            } else startup[10] = startup[11] = startup[12] = UINT64_MAX;
            if (!wide) startup = narrow_information.value_or(startup), narrow_information = startup;
            m.write(handle,startup);
            return 0;
        }
        auto information = [&](Dword& flags, Va table_handle) -> std::optional<Va> {
            if (name == "GetHandleInformation") {
                call.memory.write(call.arg(1), flags);
                return 1;
            }
            if (name == "SetHandleInformation") {
                const auto mask = Dword(call.arg(1));
                if (mask & ~(inherit | protect_from_close)) throw FileError(87, "invalid handle flags");
                if (table_handle) handles.set_flags(table_handle, mask, Dword(call.arg(2)));
                else flags = (flags & ~mask) | (Dword(call.arg(2)) & mask);
                return 1;
            }
            if (name == "CloseHandle" && (flags & protect_from_close)) return call.protected_close();
            return std::nullopt;
        };
        auto check_access = [&](Dword access) {
            if (name == "WriteFile" && !(access & 0x50000006u)) throw FileError(5,"missing write access");
            if ((name == "ReadFile" || name == "PeekNamedPipe") && !(access & 0x90000001u))
                throw FileError(5,"missing read access");
        };
        auto stream = [&](unsigned index) -> Va {
            if (name == "GetFileType") {
                auto& type = standard_types[index];
                if (!type) type = Pipe::standard_type(index);
                return type;
            }
            if (name == "WriteFile" && index != 0) {
                lock.unlock();
                return write_standard(call,index);
            }
            if (name == "ReadFile" || name == "PeekNamedPipe") {
                if (index != 0) throw FileError(5, "reading a standard output");
                if (!input) {
                    // The launcher has no interactive console. Represent stdin as an empty stream.
                    if (name == "PeekNamedPipe") throw FileError(6, "no input pipe");
                    if (!call.arg(3)) throw FileError(87, "missing stream byte count");
                    call.memory.write(call.arg(3), 0u);
                    return 1;
                }
                lock.unlock();
                return transfer(name,call,input,stop);
            }
            throw FileError(name == "WriteFile" ? 5 : 6, "invalid standard handle operation");
        };
        if (handle >= 0x100 && handle <= 0x102) {
            auto& flags = standard[handle - 0x100];
            if (!flags) throw FileError(6, "closed standard handle");
            if (auto result = information(*flags, 0)) return result;
            if (name == "CloseHandle") { flags.reset(); return 1; }
            return stream(unsigned(handle - 0x100));
        }
        if (name == "GetProcessId" && handle == UINT64_MAX) return current_id();
        if (name == "GetExitCodeProcess" && handle == UINT64_MAX) {
            call.memory.write(call.arg(1), still_active);
            return 1;
        }
        // No other table owns process handles: anything else, including a
        // null handle from a failed CreateProcess, is invalid.
        if ((name == "GetExitCodeProcess" || name == "GetProcessId") && (handle < first_handle || handle >= handle_limit))
            throw FileError(6, "not a process handle");
        if (handle < first_handle || handle >= handle_limit) return std::nullopt;
        auto& object = get(handle);
        if (auto result = information(object.flags, handle)) return result;
        if (name == "CloseHandle") {
            handles.erase(handle);
            return 1;
        }
        check_access(object.access);
        if (object.console) {
            if (name == "WaitForSingleObjectEx" && call.arg(2)) return std::nullopt;
            const auto snapshot = object;
            lock.unlock();
            return snapshot.console->invoke(name,call,snapshot.device,snapshot.access,stop,snapshot.screen);
        }
        if (object.stream >= 0) return stream(unsigned(object.stream));
        if (name == "GetFileType") {
            if (!object.pipe) throw FileError(6, "not a pipe");
            return 3;
        }
        if (name == "ReadFile" || name == "WriteFile" || name == "PeekNamedPipe") {
            auto pipe = object.pipe;
            if (!pipe) throw FileError(6, "not a pipe");
            lock.unlock(); // the peer may need this same table to send data or close
            return transfer(name,call,pipe,stop);
        }
        auto child = object.child;
        // Job objects are waited on through wait_source.
        if (object.job && name.starts_with("WaitForSingleObject")) return std::nullopt;
        if (object.pipe || object.job) throw FileError(6, "not a process");
        if (name.starts_with("WaitForSingleObject")) {
            // Alertable waits must observe the caller's APC queue as well.
            if (name.ends_with("Ex") && call.arg(2)) return std::nullopt;
            if (!(object.access & 0x100000)) throw FileError(5, "missing synchronize access");
            if (!child) {
                if (Dword(call.arg(1))) throw FileError(50, "blocking self-wait unsupported");
                return wait_timeout;
            }
            const auto primary = object.thread;
            lock.unlock();
            return child->wait(Dword(call.arg(1)),stop,primary) ? 0u : wait_timeout;
        }
        if (!(object.access & (object.thread ? 0x840 : 0x1400))) throw FileError(5,"missing query access");
        if (object.thread != (name == "GetExitCodeThread" || name == "GetThreadId" || name == "GetProcessIdOfThread"))
            throw FileError(6, "wrong process handle kind");
        if (name == "GetThreadId") return object.thread_id();
        if (name == "GetProcessId" || name == "GetProcessIdOfThread") return child ? child->id() : current_id();
        call.memory.write(call.arg(1), child ? child->exit_code(object.thread).value_or(still_active) : still_active);
        return 1;
    }
};

ProcessApi::ProcessApi(Files& files, std::filesystem::path prefix, Mode mode, Va limit,
                       Environment* env, bool wait_children, CompletionPorts* ports)
    : impl_(std::make_unique<Impl>(files, std::move(prefix), mode, limit, env, wait_children, ports)) {}
ProcessApi::~ProcessApi() {
    // An embedding host can destroy a runner without waiting for children.
    // Close outstanding start gates here too, even if guest handles are gone.
    for (const auto& [id,entry] : impl_->children)
        if (auto child=entry.process.lock()) child->cancel_start();
}
std::uint32_t ProcessApi::current_id() { return darwin::guest_process_id(); }
std::uint32_t ProcessApi::parent_id() { return darwin::guest_parent_id(); }

std::optional<std::u16string> ProcessApi::inspect_process(Va token, unsigned required_access) const {
    if (token==UINT64_MAX) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    const auto& item=impl_->get(token);
    if (item.thread || item.pipe || item.job || item.console || item.stream>=0)
        throw FileError(6,"not a process handle");
    auto access=item.access;
    if (access&0x400) access|=0x1000; // QUERY_INFORMATION grants LIMITED_INFORMATION
    if ((access&required_access)!=required_access) throw FileError(5,"insufficient process access");
    if (!item.child) return std::nullopt;
    return impl_->image_path(item.child);
}

void ProcessApi::bind_shared(std::shared_ptr<darwin::Shared> arena) {
    impl_->named.bind_shared(arena);
    impl_->jobs->bind_shared(arena);
    impl_->arena = std::move(arena);
}

bool ProcessApi::ended_by_job() const { return impl_->ended_by_job; }
std::shared_ptr<void> ProcessApi::wrap_job(const darwin::Shared::Made& made) { return impl_->jobs->wrap(made); }

std::vector<ProcessApi::ProcessInfo> ProcessApi::other_processes() const {
    std::vector<ProcessInfo> result;
    if (impl_->arena) {
        for (auto& item : impl_->arena->list())
            if (item.id != current_id()) result.push_back({item.id,item.parent,std::move(item.path),!item.primary});
        return result;
    }
    std::lock_guard lock(impl_->mutex);
    for (const auto& [id,entry] : impl_->children) {
        auto child = entry.process.lock();
        if (child && !child->exit_code()) result.push_back({id,current_id(),entry.path,!child->exit_code(true)});
    }
    return result;
}

std::optional<std::uint32_t> ProcessApi::pipe_io(Call& call, const NamedPipes::Io& io) { return impl_->named.native(call,io); }
std::uint32_t ProcessApi::allocate_thread_id() { return impl_->identifiers.thread(); }
bool ProcessApi::cancel_wait(unsigned thread) { return impl_->named.cancel_wait(thread); }

std::optional<Va> ProcessApi::query_process(Call& call) {
    constexpr Va invalid_handle = 0xc0000008, access_denied = 0xc0000022, bad_class = 0xc0000003,
                 bad_length = 0xc0000004, access_violation = 0xc0000005;
    ChildPtr child;
    std::u16string path;
    Dword access{};
    {
        std::lock_guard lock(impl_->mutex);
        const auto* item_ptr = impl_->handles.find(call.arg(0));
        if (!item_ptr) return invalid_handle;
        const auto& item = *item_ptr;
        if (item.thread || item.pipe || item.job || item.console || item.stream >= 0) return invalid_handle;
        if (!item.child) return std::nullopt;
        child = item.child;
        access = item.access;
        path = impl_->image_path(child);
    }
    if (!(access & 0x1400)) return access_denied;
    const auto kind = Dword(call.arg(1));
    const auto output = call.arg(2);
    const auto capacity = Dword(call.arg(3));
    std::vector<std::byte> data;
    auto put = [&](std::size_t offset, auto value) {
        if (data.size() < offset + sizeof(value)) data.resize(offset + sizeof(value));
        std::memcpy(data.data() + offset, &value, sizeof(value));
    };
    switch (kind) {
    case 0: // PROCESS_BASIC_INFORMATION. Every runner maps its PEB at the same address.
        put(0, Va{child->exit_code().value_or(still_active)});
        put(8, Va{0x7ff00000});
        put(16, Va{0xff});
        put(24, Va{8});
        put(32, Va{child->id()});
        put(40, Va{child->foreign() ? impl_->arena->status(child->place()).value_or(darwin::Shared::Status{}).parent : current_id()});
        break;
    case 4: { // ProcessTimes
        std::lock_guard lock(impl_->mutex);
        put(0,impl_->child_times(child));
        break;
    }
    case 7: { // ProcessDebugPort
        std::lock_guard lock(impl_->debug->mutex);
        put(0, impl_->debug->debuggees.contains(child->id()) ? ~Va{} : Va{});
        break;
    }
    case 18: put(0, std::uint16_t{0x0200}); break; // PROCESS_PRIORITY_CLASS: NORMAL, background
    case 26: put(0, Va{}); break;                    // ProcessWow64Information
    case 37: // ProcessImageInformation: the image is gone once the runner exits
        if (child->exit_code()) return Va{0xc000010a};
        return bad_class;
    case 27: case 43: { // ProcessImageFileName (NT path) / ProcessImageFileNameWin32
        auto name = path;
        if (kind == 27 && name.starts_with(u"C:\\")) name = u"\\Device\\HarddiskVolume1\\" + name.substr(3);
        const auto bytes = Dword(name.size() * 2);
        put(0, std::uint16_t(bytes));
        put(2, std::uint16_t(bytes + 2));
        put(8, output + 16);
        data.resize(16 + bytes + 2);
        std::memcpy(data.data() + 16, name.data(), bytes);
        break;
    }
    default:
        return bad_class;
    }
    try {
        if (call.arg(4)) call.memory.write(call.arg(4), Dword(data.size()));
        if (capacity < data.size()) return bad_length;
        call.memory.write(output, data.data(), data.size());
    } catch (const MemoryFault&) { return access_violation; }
    return Va{0};
}
const std::shared_ptr<darwin::Shared>& ProcessApi::arena() const { return impl_->arena; }

void ProcessApi::bind_parameters(Va parameters, std::array<Va,2> narrow) {
    impl_->parameters = parameters;
    impl_->narrow_startup = narrow;
}
void ProcessApi::set_console_subsystem(bool console) {
    std::lock_guard lock(impl_->mutex);
    impl_->console_subsystem = console;
}
void ProcessApi::trace_children() { impl_->trace_children = true; }

void ProcessApi::inherit_network(bool host, std::function<std::string()> group) {
    impl_->host_network = host;
    impl_->network_group = std::move(group);
}
void ProcessApi::inherit_audio(bool instant) { impl_->instant_audio = instant; }
void ProcessApi::inherit_controllers(std::string source) { impl_->controllers = std::move(source); }
void ProcessApi::inherit_d3d(std::vector<std::string> routes) { impl_->d3d_routes = std::move(routes); }
void ProcessApi::bind_events(std::function<std::function<void()>(Va)> events) {
    impl_->named.bind_events(std::move(events));
}

void ProcessApi::bind_files(Streams streams) { impl_->file_streams = std::move(streams); }

std::optional<unsigned> ProcessApi::standard_stream(Va handle) const {
    std::lock_guard lock(impl_->mutex);
    if (handle >= 0x100 && handle <= 0x102) {
        if (!impl_->standard[handle - 0x100]) return std::nullopt;
        return unsigned(handle - 0x100);
    }
    const auto* obj = impl_->handles.find(handle);
    if (!obj || obj->stream < 0) return std::nullopt;
    return unsigned(obj->stream);
}

std::optional<ProcessApi::Remote> ProcessApi::remote(Va handle) const {
    std::lock_guard lock(impl_->mutex);
    const auto* object = impl_->handles.find(handle);
    if (!object) return std::nullopt;
    if (object->pipe || object->job || object->console || object->stream >= 0) return std::nullopt;
    return Remote{object->child,object->thread,object->access,object->thread && object->child ? object->thread_id() : 0};
}

ChildPtr ProcessApi::process_by_id(std::uint32_t id) {
    std::lock_guard lock(impl_->mutex);
    return impl_->process_by_id(id);
}
std::u16string ProcessApi::image_path(const ChildPtr& process) const {
    std::lock_guard lock(impl_->mutex);
    return impl_->image_path(process);
}
Va ProcessApi::open_thread(const ChildPtr& process, std::uint32_t tid, std::uint32_t access, std::uint32_t flags) {
    std::lock_guard lock(impl_->mutex);
    Object object{};
    object.child = process;
    object.thread = true;
    object.tid = tid;
    object.access = access;
    object.flags = flags;
    return impl_->add(std::move(object));
}

std::optional<Transfer> ProcessApi::export_handle(Va handle) {
    if (NamedPipes::owns(handle)) return impl_->named.export_handle(handle);
    std::lock_guard lock(impl_->mutex);
    if (handle >= 0x100 && handle <= 0x102) {
        const auto& flags = impl_->standard[handle-0x100];
        if (!flags) return std::nullopt;
        Object object{};
        object.stream = int(handle-0x100);
        object.flags = *flags;
        return impl_->pass(object);
    }
    const auto* obj = impl_->handles.find(handle);
    return !obj ? std::nullopt : std::optional(impl_->pass(*obj));
}

Va ProcessApi::import_handle(Transfer& from, std::uint32_t access, std::uint32_t flags, Va exact) {
    if (from.kind == Transfer::Kind::named_pipe) return impl_->named.import_handle(from,access,flags,exact);
    std::lock_guard lock(impl_->mutex);
    return impl_->receive(from,access,flags,exact);
}

std::vector<Va> ProcessApi::inheritable() const {
    auto result = impl_->named.inheritable();
    std::lock_guard lock(impl_->mutex);
    impl_->handles.append_inheritable(result);
    return result;
}

void ProcessApi::bind_inheritance(Inheritance inheritance) { impl_->pass_on = std::move(inheritance); }

void ProcessApi::bind_names(ObjectNames& names) { impl_->names = &names; }

Va ProcessApi::insert_job(const std::shared_ptr<void>& job, const std::u16string& path, std::uint32_t access,
                          std::uint32_t flags) {
    std::lock_guard lock(impl_->mutex);
    Object object{};
    object.access = access;
    object.flags = flags;
    object.job = job ? std::static_pointer_cast<Job>(job) : impl_->new_job(path);
    return impl_->add(std::move(object));
}

std::shared_ptr<void> ProcessApi::job_object(Va handle) const {
    std::lock_guard lock(impl_->mutex);
    const auto* obj = impl_->handles.find(handle);
    return !obj ? nullptr : obj->job;
}

std::optional<std::u16string> ProcessApi::pipe_name(Va handle) {
    return NamedPipes::owns(handle) ? impl_->named.name(handle) : std::nullopt;
}

void ProcessApi::request_stop() {
    impl_->stop.request_stop();
    impl_->named.request_stop();
    impl_->mailslots.request_stop();
    // A debugger's exit ends its debuggees unless DebugSetProcessKillOnExit(FALSE).
    auto& state = *impl_->debug;
    std::vector<ChildPtr> victims;
    {
        std::lock_guard lock(state.mutex);
        if (state.kill_on_exit)
            for (const auto& [pid,debuggee] : state.debuggees) victims.push_back(debuggee.child);
        state.debuggees.clear();
    }
    for (const auto& child : victims) child->terminate(0);
}

WaitSource ProcessApi::wait_source(Va handle, std::function<void()> wake) {
    if (handle == UINT64_MAX) return {[] { return false; }}; // the current process
    if (NamedPipes::owns(handle)) return impl_->named.wait_source(handle,std::move(wake));
    if (handle < first_handle || handle >= handle_limit) return {{},6};
    std::lock_guard lock(impl_->mutex);
    const auto* obj_ptr = impl_->handles.find(handle);
    if (!obj_ptr) return {{},6};
    const auto& object = *obj_ptr;
    if (object.job) {
        if (!(object.access & 0x100000)) return {{},5};
        return object.job->wait_source();
    }
    if (object.pipe || object.stream >= 0) return {{},6};
    if (object.console) {
        if (object.device != Console::Device::input) return {{},6};
        if (!(object.access & 0x90100001u)) return {{},5};
        return object.console->wait_source(std::move(wake));
    }
    if (!(object.access & 0x100000)) return {{},5}; // SYNCHRONIZE
    if (!object.child) return {[] { return false; }};
    auto child = object.child;
    child->notify_exit(std::move(wake));
    return {[child,primary=object.thread] { return child->exit_code(primary).has_value(); }};
}

ChildReport ProcessApi::finish_children() {
    request_stop();
    if (impl_->arena) impl_->arena->ending();
    // All guest threads and detach callbacks have finished. Drop the
    // parent's pipe endpoints before waiting, so readers can observe EOF.
    std::vector<ChildPtr> children;
    {
        std::lock_guard lock(impl_->mutex);
        for (const auto& [id,entry] : impl_->children)
            if (auto child=entry.process.lock()) child->cancel_start();
        impl_->handles.clear();
        impl_->input.reset();
        children.swap(impl_->supervised);
    }
    ChildReport result;
    for (const auto& child : children) result.append(child->join());
    return result;
}

bool ProcessApi::supports(std::string_view name) {
    return process_service_known(name) || NamedPipes::supports(name) || Mailslots::supports(name) ||
           Console::supports(name);
}

std::optional<Va> ProcessApi::dispatch(std::string_view name, Call& call) {
    // Thread events and mutexes are commonly probed here before ThreadApi.
    // Their tokens need neither the process lock nor the pipe dispatchers.
    if (name == "WaitForSingleObject" || name == "WaitForSingleObjectEx" || name == "CloseHandle" ||
        name == "GetHandleInformation" || name == "SetHandleInformation" || name == "GetThreadId" ||
        name == "GetExitCodeThread" || name == "GetProcessIdOfThread") {
        const auto token = call.arg(0);
        if ((token < 0x100 || token > 0x102) && (token < first_handle || token >= handle_limit) &&
            !NamedPipes::owns(token) && !Mailslots::owns(token)) return std::nullopt;
    }
    // Only a separator or "co" can introduce a local pipe, mailslot or
    // console device. Keep the checked drive probe for non-flat memory.
    if ((name == "CreateFileW" || name == "CreateFileA") && !impl_->stop.stop_requested()) {
        const auto path = call.arg(0);
        const auto disk_path = [&]<class T>() {
            if (!path) return false;
            T prefix[2];
            if (const auto* p = direct_span(call.memory,path,sizeof prefix,fast_read)) {
                std::memcpy(prefix,p,sizeof prefix);
                return prefix[0] && prefix[0] != '\\' && prefix[0] != '/' &&
                       static_cast<unsigned>(prefix[0]) < 128 &&
                       ((prefix[0] | 32) != 'c' || (prefix[1] | 32) != 'o');
            }
            return sizeof(T) == 2 && (call.memory.read<char16_t>(path) | 32) == u'c' &&
                   call.memory.read<char16_t>(path+2) == u':';
        };
        try {
            if (name.back() == 'W' ? disk_path.operator()<char16_t>() : disk_path.operator()<char>())
                return std::nullopt;
        } catch (const MemoryFault&) {
            call.error(998);
            return UINT64_MAX;
        }
    }
    // CRT line output probes the device and writes through these handles
    // repeatedly. Only invoke() owns their liveness and access checks.
    const bool io = name == "GetFileType" || name == "WriteFile" || name == "ReadFile";
    const auto token = io ? call.arg(0) : 0;
    if (!(token >= 0x100 && token <= 0x102) && !(token >= first_handle && token < handle_limit)) {
        if (!supports(name)) return std::nullopt;
        // The local pipe namespace and its handle tokens never cross into the
        // disk path resolver or the anonymous pipe/process handle table.
        const bool console = Console::supports(name);
        if (!console && !name.starts_with("CreateProcess") && !name.starts_with("GetStartupInfo") && name != "CreatePipe") {
            if (auto result = impl_->named.dispatch(name,call)) return result;
            if (auto result = impl_->mailslots.dispatch(name,call)) return result;
        }
        if (!console && name != "CreateFileW" && name != "CreateFileA" &&
            !process_service_known(name)) return std::nullopt;
    }
    try {
        if (name=="IsWow64Process" || name=="IsWow64Process2") {
            // Guest images admitted by this runtime are AMD64 PE32+. These
            // fields describe the Windows target, never the Darwin host ISA.
            inspect_process(call.arg(0),0x1000);
            if (name=="IsWow64Process") call.memory.write<unsigned>(call.arg(1),0);
            else {
                if (call.arg(2)) call.memory.check_write(call.arg(2),2);
                call.memory.write<std::uint16_t>(call.arg(1),0);
                if (call.arg(2)) call.memory.write<std::uint16_t>(call.arg(2),0x8664);
            }
            return 1;
        }
        return impl_->invoke(name, call);
    } catch (const FileError& error) {
        call.error(error.code);
    } catch (const MemoryFault&) {
        call.error(998);
    } catch (const std::bad_alloc&) {
        call.error(8);
    }
    if (name == "GetStdHandle" || name == "CreateFileA" || name == "CreateFileW" || name == "CreateConsoleScreenBuffer") return UINT64_MAX;
    return name=="ResumeThread" || name.starts_with("WaitForSingleObject") ? UINT32_MAX : 0;
}

} // namespace transmute::win64
