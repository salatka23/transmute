#include "win64/runtime/process.hpp"

#include "win64/abi/call.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/console.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/environment.hpp"
#include "win64/runtime/mailslots.hpp"
#include "win64/runtime/named_pipes.hpp"
#include "win64/runtime/jobs.hpp"
#include "win64/runtime/object_names.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>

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
constexpr std::string_view names[]{
    "GetStdHandle","SetStdHandle","OpenProcess","IsWow64Process","IsWow64Process2","ResumeThread",
    "CreateJobObjectA","CreateJobObjectW","OpenJobObjectA","OpenJobObjectW",
    "SetInformationJobObject","QueryInformationJobObject",
    "AssignProcessToJobObject","IsProcessInJob","TerminateJobObject","TerminateProcess",
    "DuplicateHandle", "CreateProcessW", "CreateProcessA", "CreatePipe", "PeekNamedPipe", "GetHandleInformation",
    "SetHandleInformation", "GetExitCodeProcess", "GetExitCodeThread", "GetProcessId", "GetThreadId", "GetProcessIdOfThread",
    "GetStartupInfoW", "GetStartupInfoA", "WaitForSingleObject", "WaitForSingleObjectEx",
    "CloseHandle", "ReadFile", "WriteFile", "GetFileType",
    "GetNamedPipeInfo", "SetNamedPipeHandleState", "GetNamedPipeHandleStateW", "GetNamedPipeHandleStateA",
    "NtQueryInformationFile", "NtQueryVolumeInformationFile",
    "WaitForDebugEvent", "WaitForDebugEventEx", "ContinueDebugEvent", "DebugActiveProcess",
    "DebugActiveProcessStop", "DebugSetProcessKillOnExit", "DebugBreakProcess", "CheckRemoteDebuggerPresent"
};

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
    std::shared_ptr<JobHandle> job{};
    std::shared_ptr<Console> console{};
    Console::Device device{Console::Device::none};
    Console::ScreenPtr screen{}; // of an output handle
};

void check_buffer(Memory& memory, Va address, Va length, unsigned access = Write) {
    if (!length) return;
    if (!address || length > UINT64_MAX - address) throw FileError(998, "invalid process buffer");
    for (Va p = address; p < address + length; p += page_size - (p & (page_size - 1)))
        if ((memory.rights(p) & (access | Guard)) != access) throw FileError(998, "process buffer protection");
}

Dword inheritance(Memory& memory, Va attributes) {
    if (!attributes) return 0;
    if (memory.read<Dword>(attributes) < 24) throw FileError(87, "invalid SECURITY_ATTRIBUTES");
    if (memory.read<Va>(attributes + 8)) throw FileError(50, "custom security descriptors unsupported");
    return memory.read<Dword>(attributes + 16) ? inherit : 0;
}

void check_image(File& file) {
    // Reject non-AMD64 launch requests before creating another process.
    // The child's normal PE loader validates the full image and dependencies.
    std::array<unsigned char, 64> dos{};
    if (file.read_at(dos.data(), dos.size(), 0) != dos.size() || dos[0] != 'M' || dos[1] != 'Z')
        throw FileError(193, "invalid DOS header");
    Dword offset{};
    std::memcpy(&offset, dos.data() + 60, sizeof(offset));
    std::array<unsigned char, 26> pe{};
    if (file.read_at(pe.data(), pe.size(), offset) != pe.size() || std::memcmp(pe.data(), "PE\0\0", 4))
        throw FileError(193, "invalid PE signature");
    if (pe[4] != 0x64 || pe[5] != 0x86) throw FileError(216, "expected AMD64 executable");
    if (pe[24] != 0x0b || pe[25] != 0x02 || !(pe[22] & 2) || (pe[23] & 0x20))
        throw FileError(193, "expected PE32+ executable");
}

// ImageBase and the entry point of a checked AMD64 PE32+ image.
std::pair<Va,Va> image_layout(File& file) {
    std::array<unsigned char, 64> dos{};
    file.read_at(dos.data(), dos.size(), 0);
    Dword offset{};
    std::memcpy(&offset, dos.data() + 60, sizeof(offset));
    std::array<unsigned char, 48> optional{};
    if (file.read_at(optional.data(), optional.size(), offset + 24) != optional.size()) return {};
    Dword entry{};
    Va base{};
    std::memcpy(&entry, optional.data() + 16, 4);
    std::memcpy(&base, optional.data() + 24, 8);
    return {base, entry ? base + entry : 0};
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
            result[0] = reader ? 0x120089u : 0x120116u;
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

Va write_standard(Call& call, unsigned stream) {
    auto* file = stream == 1 ? stdout : stderr;
    const auto size = Dword(call.arg(2));
    if (call.arg(3)) call.memory.write(call.arg(3),0u);
    check_buffer(call.memory,call.arg(1),size,Read);
    std::array<char,16384> data;
    Dword written = 0;
    while (written < size) {
        const auto part = std::min<std::size_t>(size-written,data.size());
        call.memory.read(call.arg(1)+written,data.data(),part);
        const auto n = std::fwrite(data.data(),1,part,file);
        written += Dword(n);
        if (n != part) break;
    }
    if (call.arg(3)) call.memory.write(call.arg(3),written);
    if (written != size || std::fflush(file)) throw FileError(109,"standard output pipe closed");
    return 1;
}

Va transfer(std::string_view name, Call& call, const Pipe::Ptr& pipe, Cancellation& stop) {
    auto& m = call.memory;
    auto arg = [&](unsigned i) { return call.arg(i); };
    const auto buffer = arg(1);
    const auto bytes = static_cast<Dword>(arg(2));
    std::array<std::byte, 65536> chunk;
    if (name == "PeekNamedPipe") {
        const auto size = std::min<std::size_t>(bytes, chunk.size());
        check_buffer(m, buffer, size);
        const auto [copied, total] = pipe->peek(chunk.data(), size);
        if (copied) m.write(buffer, chunk.data(), copied);
        if (arg(3)) m.write(arg(3), Dword(copied));
        if (arg(4)) m.write(arg(4), Dword(total));
        if (arg(5)) m.write(arg(5), 0u);
        return 1;
    }
    if (arg(4)) throw FileError(50, "overlapped anonymous pipes unsupported");
    if (!arg(3)) throw FileError(87, "missing pipe byte count");
    m.write(arg(3), 0u);
    const bool reading = name == "ReadFile";
    if (reading != pipe->readable()) throw FileError(5, "wrong pipe direction");
    check_buffer(m, buffer, bytes, reading ? Write : Read);
    if (reading) {
        const auto n = pipe->read(chunk.data(),std::min<std::size_t>(bytes,chunk.size()),stop);
        m.write(buffer, chunk.data(), n);
        m.write(arg(3), Dword(n));
    } else {
        for (Dword done = 0; done < bytes;) {
            const auto part = std::min<std::size_t>(bytes - done, chunk.size());
            m.read(buffer + done, chunk.data(), part);
            const auto sent = pipe->write(chunk.data(),part,stop);
            done += Dword(sent);
            m.write(arg(3), done);
            if (sent != part) break;
        }
    }
    return 1;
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
    std::map<Va, Object> handles;
    struct ChildEntry { std::weak_ptr<darwin::Child> process; std::u16string path; };
    std::map<Dword, ChildEntry> children;
    darwin::Identifiers identifiers;
    Va next{first_handle};
    Pipe::Ptr input = Pipe::inherited_stream(0);
    CompletionPorts* ports;
    // Every live job, named jobs, and the jobs this process belongs to.
    // Children launched here join this process's jobs unless they break away.
    std::vector<std::weak_ptr<Job>> jobs;
    ObjectNames own_names;
    ObjectNames* names{&own_names}; // the process's, once bound
    std::vector<std::weak_ptr<Job>> own_jobs;
    std::shared_ptr<DebugState> debug = std::make_shared<DebugState>();
    // Guest handle state must never close or modify the runner's file descriptors.
    std::array<std::optional<Dword>,3> standard{inherit,inherit,inherit};
    std::array<Va,3> assigned{0x100,0x101,0x102};
    Va parameters{};
    std::array<Va,2> narrow_startup{}; // title and desktop, for GetStartupInfoA

    Impl(Files& files, std::filesystem::path prefix, Mode mode, Va limit, Environment* env, bool wait_children,
         CompletionPorts* ports)
        : files(files), prefix(std::filesystem::absolute(prefix)), mode(mode), limit(limit),
          environment(env), wait_children(wait_children), named(ports,files), ports(ports) {}

    Va add(Object object) {
        if (handles.size() >= handle_limit - first_handle) throw FileError(4, "process handle table full");
        for (;;) {
            auto token = next++;
            if (next == handle_limit) next = first_handle;
            if (handles.try_emplace(token, std::move(object)).second) return token;
        }
    }

    Object& get(Va token) {
        auto it = handles.find(token);
        if (it == handles.end()) throw FileError(6, "invalid process handle");
        return it->second;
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
        const auto it = handles.find(token);
        if (it == handles.end()) return {{}, -1, file_streams ? file_streams(token,in) : nullptr};
        const auto& object = it->second;
        if (!(object.flags & inherit) || !(object.access & (in ? 0x90000001u : 0x50000006u))) return {};
        if (object.stream >= 0)
            return (object.stream == 0) == in && (!in || input) ? darwin::Redirect{{}, object.stream, {}} : darwin::Redirect{};
        if (!object.pipe || object.pipe->readable() != in) return {};
        return {object.pipe, -1, {}};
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
                const auto it = handles.find(token);
                if (it == handles.end() || it->second.console != console) tokens[i] = token;
            }
            set_standard(call.memory,tokens);
            std::erase_if(handles,[&](const auto& pair) { return pair.second.console == console; });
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
        if (Dword(call.arg(4)) != 3) throw FileError(87,"console requires OPEN_EXISTING");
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
        if (id != current_id()) {
            const auto found = children.find(id);
            if (found == children.end() || !(object.child = found->second.process.lock()))
                throw FileError(87,"unknown guest process");
        }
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

    std::vector<std::shared_ptr<Job>> live_jobs() {
        std::erase_if(jobs,[](const auto& weak) { return weak.expired(); });
        std::vector<std::shared_ptr<Job>> result;
        for (const auto& weak : jobs) if (auto job = weak.lock()) result.push_back(std::move(job));
        return result;
    }

    // Every handle to a job shares one JobHandle.
    std::shared_ptr<JobHandle> new_job(const std::u16string& path) {
        auto job = std::make_shared<Job>(ports);
        jobs.push_back(job);
        auto handle = std::make_shared<JobHandle>(std::move(job));
        if (!path.empty()) names->insert(path,ObjectType::Job,handle);
        return handle;
    }

    Va job_api(std::string_view name, Call& call) {
        const auto token = call.arg(0);
        auto& m = call.memory;
        auto find_name = [&](Va address) {
            const auto text = name.ends_with('W') ? call.wide(address) : utf16(call.narrow(address));
            auto found = names->find_win32(text);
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
                object.job = std::static_pointer_cast<JobHandle>(found.object);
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
                object.job = std::static_pointer_cast<JobHandle>(found.object);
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
            return target.job->job;
        };
        // The calling process is a null child with its own ID.
        auto as_process = [&](Va handle, Dword access) -> std::pair<ChildPtr,Dword> {
            if (handle == UINT64_MAX) return {{},current_id()};
            const auto& item = get(handle);
            if (item.thread || item.pipe || item.stream >= 0 || item.job || item.console)
                throw FileError(6,"not a process");
            if ((item.access & access) != access) throw FileError(5,"insufficient process access");
            return {item.child,item.child ? item.child->id() : current_id()};
        };
        if (name == "IsProcessInJob") {
            const auto [child,id] = as_process(token,0x1000);
            const auto target = call.arg(1);
            bool match{};
            if (target) match = as_job(target,4)->contains(id);
            else for (const auto& job : live_jobs()) match = match || job->contains(id);
            m.write(call.arg(2),Dword(match));
            return 1;
        }
        if (name == "TerminateProcess") {
            const auto [child,id] = as_process(token,1);
            if (!child || !child->terminate(Dword(call.arg(1)))) throw FileError(5,"process not active");
            return 1;
        }
        if (name == "TerminateJobObject") {
            as_job(token,8)->terminate(Dword(call.arg(1)));
            return 1;
        }
        if (name == "AssignProcessToJobObject") {
            const auto job = as_job(token,1);
            const auto [child,id] = as_process(call.arg(1),0x101);
            if (child && child->exit_code()) throw FileError(5,"process has exited");
            job->assign(child,id);
            if (!child) own_jobs.push_back(job);
            return 1;
        }
        const bool query = name == "QueryInformationJobObject";
        // A null job handle in a query names the caller's job.
        std::shared_ptr<Job> job;
        if (query && !token) {
            for (const auto& weak : own_jobs) if (auto owned = weak.lock()) job = owned;
            if (!job) throw FileError(6,"process is not in a job");
        } else job = as_job(token,query ? 4 : 2);
        const auto kind = Dword(call.arg(1)), size = Dword(call.arg(3));
        if (query) return job->query(m,kind,call.arg(2),size,call.arg(4));
        return job->set(m,kind,call.arg(2),size);
    }

    // CreateProcess: the jobs a new child joins. Throws when breakaway is
    // requested from a job that does not allow it.
    std::vector<std::shared_ptr<Job>> inherited_jobs(Dword creation, Va attributes, Memory& m) {
        std::vector<std::shared_ptr<Job>> result;
        const bool breakaway = creation & 0x01000000u; // CREATE_BREAKAWAY_FROM_JOB
        for (const auto& weak : own_jobs) {
            auto job = weak.lock();
            if (!job) continue;
            const auto flags = job->limit_flags();
            if (flags & Job::silent_breakaway) continue;
            if (breakaway) {
                if (!(flags & Job::breakaway_ok)) throw FileError(5,"job does not allow breakaway");
                continue;
            }
            result.push_back(std::move(job));
        }
        // PROC_THREAD_ATTRIBUTE_JOB_LIST in a STARTUPINFOEX attribute list
        // (layout from InitializeProcThreadAttributeList in compat.cpp).
        if (attributes) {
            const auto used = m.read<Dword>(attributes);
            for (Dword i = 0; i < used && i < 64; ++i) {
                const auto entry = attributes + 16 + 24 * Va{i};
                if (m.read<Va>(entry) != 0x2000d) continue;
                const auto list = m.read<Va>(entry+8), bytes = m.read<Va>(entry+16);
                for (Va offset = 0; offset + 8 <= bytes; offset += 8)
                    result.push_back(as_listed_job(m.read<Va>(list+offset)));
            }
        }
        return result;
    }

    std::shared_ptr<Job> as_listed_job(Va handle) {
        auto& target = get(handle);
        if (!target.job) throw FileError(6,"not a job");
        if ((target.access & 1) != 1) throw FileError(5,"insufficient job access");
        return target.job->job;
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
            const auto found = children.find(pid);
            ChildPtr child;
            if (found == children.end() || !(child = found->second.process.lock())) throw FileError(87,"unknown process");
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

    // The part of a STARTUPINFO that its reader in the child can use. The CRT's
    // private data (lpReserved2) names handles of this process and stays here.
    darwin::StartupFields startup_fields(Memory& m, Va startup, bool wide, const std::u16string& image) {
        darwin::StartupFields fields;
        const auto text = [&](Va address) {
            Call call(m,std::span<const Va>{});
            auto value = wide ? call.wide(address) : utf16(call.narrow(address));
            if (value.size() > 32766) throw FileError(87,"STARTUPINFO text too long");
            return value;
        };
        m.read(startup+32,fields.values.data(),32);
        fields.values[8] = m.read<std::uint16_t>(startup+64);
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

    Va launch(Call& call, bool wide) {
        auto& m = call.memory;
        auto arg = [&](unsigned i) { return call.arg(i); };
        auto text = [&](unsigned i) {
            if (!arg(i)) return std::u16string{};
            return wide ? call.wide(arg(i)) : utf16(call.narrow(arg(i)));
        };
        auto application = text(0), command = text(1);
        if (arg(0) && application.empty()) throw FileError(3, "empty application name");
        const bool searched = application.empty();
        if (searched) {
            auto args = split_command_line(command);
            if (args.empty() || args.front().find_first_not_of(u' ') == std::u16string::npos) throw FileError(87, "empty child command");
            application = std::move(args.front());
            auto last = application.substr(application.find_last_of(u"\\/") + 1);
            if (last.find(u'.') == last.npos) application += u".exe";
        }
        if (command.empty()) command = u"\"" + application + u"\"";
        if (command.size() >= 32767) throw FileError(206, "child command too long");
        const bool suspended = Dword(arg(5)) & 4;
        const bool debugged = Dword(arg(5)) & 3; // DEBUG_PROCESS, DEBUG_ONLY_THIS_PROCESS
        // Accepted without effect: console and process-group placement,
        // job breakaway, default error mode, priority classes, inherited
        // affinity and STARTUPINFOEX attribute lists (which only narrow the
        // inherited handles; children receive standard streams only).
        // Protected or packaged creation remains unsupported.
        constexpr Dword accepted = 3u | 0x08000000u | 0x400u | 4u | 0x8u | 0x10u | 0x200u | 0x80000u |
            0x04000000u | 0x01000000u | 0x10000u | 0x20u | 0x40u | 0x80u | 0x4000u | 0x8000u;
        if (Dword(arg(5)) & ~accepted)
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
            try { return files.open(application, 0x80000000u, 1, 3); }
            catch (const FileError& e) {
                // A command line that names no possible file names no file.
                if (searched && e.code == 123) throw FileError(2, "invalid program name");
                throw;
            }
        }();
        check_image(*image);
        const auto creation = Dword(arg(5));
        const auto job_list = inherited_jobs(creation, (creation & 0x80000u) && m.read<Dword>(startup) >= 112
                                                           ? m.read<Va>(startup + 104) : 0, m);
        const auto image_path = files.final_name(*image);
        std::array<darwin::Redirect, 3> streams{};
        const bool redirected = m.read<Dword>(startup + 60) & 0x100;
        for (unsigned index = 0; index < streams.size(); ++index) {
            const auto token = redirected ? m.read<Va>(startup + 80 + 8 * index) : standard_token(m,index);
            // Without STARTF_USESTDHANDLES a console program shares its
            // parent's console streams even when it inherits no handles.
            const bool console_stream = !redirected && token >= 0x100 && token <= 0x102;
            streams[index] = redirect(token,index,arg(4) || console_stream);
        }
        if (handles.size() > handle_limit - first_handle - 2) throw FileError(4, "process handle table full");
        auto block = arg(6) ? Environment::read_block(m, arg(6), Dword(arg(5)) & 0x400u)
                            : environment ? environment->snapshot() : std::u16string(2, 0);
        std::vector<std::string> arguments{"--prefix", prefix.string(), "--engine",
            mode == Mode::Jit ? "jit" : "interp", "--limit", std::to_string(limit),
            "--command-line", utf8(command), "--cwd", utf8(cwd)};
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
        const auto [id,channel] = identifiers.process(files);
        auto child = darwin::Child::spawn(*image,std::move(arguments),streams,std::move(block),
                                          startup_fields(m,startup,wide,image_path),id,channel,
                                          suspended || debugged);
        if (!(children.size() & 31)) std::erase_if(children,[](const auto& entry) { return entry.second.process.expired(); });
        Va process{}, thread{};
        try {
            children.emplace(id,ChildEntry{child,image_path});
            if (wait_children) supervised.push_back(child);
            process = add({{}, child, process_flags});
            thread = add({{}, child, thread_flags, true});
            std::array<Va, 3> out{process, thread, (Va{id+1} << 32) | id};
            m.write(info, out);
            // A suspended child joins before it runs; the job sees it at once.
            for (const auto& job : job_list) job->assign(child,id);
            if (debugged) {
                const auto [base,entry] = image_layout(*image);
                debug_attach(child,id,base,entry,!suspended);
            }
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
        if (name == "CreateProcessW" || name == "CreateProcessA") return launch(call, name.ends_with('W'));
        const auto handle = call.arg(0);
        if (name=="ResumeThread") {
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
            const auto it = handles.find(handle);
            if (it == handles.end()) return 0xc0000008u;
            const auto& object = it->second;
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
                const std::array<Dword,4> values{Dword(server),0,pipe ? pipe->capacity() : 0u,1};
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
            startup[8] = m.read<std::uint16_t>(parameters+0xa8);
            m.read(parameters+0x20,&startup[10],24);
            m.write(handle,startup);
            return 0;
        }
        auto information = [&](Dword& flags) -> std::optional<Va> {
            if (name == "GetHandleInformation") {
                call.memory.write(call.arg(1), flags);
                return 1;
            }
            if (name == "SetHandleInformation") {
                const auto mask = Dword(call.arg(1));
                if (mask & ~(inherit | protect_from_close)) throw FileError(87, "invalid handle flags");
                flags = (flags & ~mask) | (Dword(call.arg(2)) & mask);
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
            if (name == "GetFileType") return Pipe::standard_type(index);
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
            if (auto result = information(*flags)) return result;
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
        if (auto result = information(object.flags)) return result;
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
        if (name == "GetThreadId") return child->id()+1;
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
    return impl_->children.at(item.child->id()).path;
}

std::vector<ProcessApi::ChildInfo> ProcessApi::active_children() const {
    std::lock_guard lock(impl_->mutex);
    std::vector<ChildInfo> result;
    for (const auto& [id,entry] : impl_->children) {
        auto child = entry.process.lock();
        if (child && !child->exit_code()) result.push_back({id,entry.path,!child->exit_code(true)});
    }
    return result;
}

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
        const auto it = impl_->handles.find(call.arg(0));
        if (it == impl_->handles.end()) return invalid_handle;
        const auto& item = it->second;
        if (item.thread || item.pipe || item.job || item.console || item.stream >= 0) return invalid_handle;
        if (!item.child) return std::nullopt;
        child = item.child;
        access = item.access;
        if (const auto entry = impl_->children.find(child->id()); entry != impl_->children.end()) path = entry->second.path;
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
        put(40, Va{current_id()});
        break;
    case 4: data.resize(32); break; // ProcessTimes: not sampled across runners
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
    const auto it = impl_->handles.find(handle);
    if (it == impl_->handles.end() || it->second.stream < 0) return std::nullopt;
    return unsigned(it->second.stream);
}

std::optional<ProcessApi::Remote> ProcessApi::remote(Va handle) const {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->handles.find(handle);
    if (it == impl_->handles.end()) return std::nullopt;
    const auto& object = it->second;
    if (object.pipe || object.job || object.console || object.stream >= 0) return std::nullopt;
    return Remote{object.child,object.thread,object.access};
}

void ProcessApi::bind_names(ObjectNames& names) { impl_->names = &names; }

Va ProcessApi::insert_job(const std::shared_ptr<void>& job, const std::u16string& path, std::uint32_t access,
                          std::uint32_t flags) {
    std::lock_guard lock(impl_->mutex);
    Object object{};
    object.access = access;
    object.flags = flags;
    object.job = job ? std::static_pointer_cast<JobHandle>(job) : impl_->new_job(path);
    return impl_->add(std::move(object));
}

std::shared_ptr<void> ProcessApi::job_object(Va handle) const {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->handles.find(handle);
    return it == impl_->handles.end() ? nullptr : it->second.job;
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
    if (handle < first_handle || handle >= handle_limit) return {{},6};
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->handles.find(handle);
    if (it == impl_->handles.end()) return {{},6};
    const auto& object = it->second;
    if (object.job) {
        if (!(object.access & 0x100000)) return {{},5};
        return object.job->job->wait_source(std::move(wake));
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
    return std::ranges::find(names, name) != std::end(names) || NamedPipes::supports(name) || Mailslots::supports(name) ||
           Console::supports(name);
}

std::optional<Va> ProcessApi::dispatch(std::string_view name, Call& call) {
    if (!supports(name)) return std::nullopt;
    // The local pipe namespace and its handle tokens never cross into the
    // disk path resolver or the anonymous pipe/process handle table.
    const bool console = Console::supports(name);
    if (!console && !name.starts_with("CreateProcess") && !name.starts_with("GetStartupInfo") && name != "CreatePipe") {
        if (auto result = impl_->named.dispatch(name,call)) return result;
        if (auto result = impl_->mailslots.dispatch(name,call)) return result;
    }
    if (!console && name != "CreateFileW" && name != "CreateFileA" &&
        std::ranges::find(names,name) == std::end(names)) return std::nullopt;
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
