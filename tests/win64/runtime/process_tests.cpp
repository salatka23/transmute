#include "win64/abi/call.hpp"
#include "win64/cancellation.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/process.hpp"
#include "win64/runtime/threads.hpp"

#include <atomic>

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <initializer_list>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;
namespace fs = std::filesystem;

namespace {

constexpr Va outputs = 0x11000, data = 0x11100, count = 0x11200, destination = 0x11300, attributes = 0x11400;
constexpr Va command = 0x11500, startup = 0x11600, process_info = 0x11700;

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

struct Scratch {
    fs::path path;
    explicit Scratch(const fs::path& base) {
        path = base / ("win64-process-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        check(fs::create_directory(path), "cannot create scratch directory");
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct Process {
    Memory memory;
    Files files;
    FileApi file_api;
    std::atomic_uint callbacks{};
    ThreadApi threads{[this](unsigned,Va entry,std::span<const Va> arguments) {
        check(entry == 0x1234 && arguments.size() == 2 && arguments[0] == 0x5678 && !arguments[1],
              "registered child wait callback");
        ++callbacks;
        callbacks.notify_all();
        return 0u;
    }};
    ProcessApi api;
    std::shared_ptr<darwin::Shared> arena;
    unsigned last{};
    ~Process() { arena->silence(); }
    explicit Process(const fs::path& prefix) : files(prefix), file_api(files), api(files, prefix, Mode::Jit, 1000000, nullptr, false, &file_api.completion_ports()) {
        // Jobs live in the state that the processes of a prefix share.
        arena = darwin::Shared::open(files);
        check(bool(arena), "shared state");
        arena->enter(ProcessApi::current_id(), 0, u"C:\\test.exe");
        api.bind_shared(arena);
        api.bind_events([this](Va handle) { return threads.io_event(handle); });
        threads.bind_waits([this](Va handle,std::function<void()> wake) {
            return api.wait_source(handle,std::move(wake));
        });
        memory.map(0x10000, 4 * page_size, Read | Write);
        memory.write(startup, 104u);
        memory.write(attributes, 24u);
        memory.write(attributes + 16, 1u);
    }
    Va operator()(std::string_view service, std::initializer_list<Va> args) {
        check(ProcessApi::supports(service) || FileApi::supports(service) || ThreadApi::supports(service), "process support table");
        Call call(memory, std::span(args.begin(), args.size()));
        auto response = api.dispatch(service, call);
        if (!response) response = file_api.dispatch(service,call);
        if (!response) response = threads.dispatch(service,call);
        check(bool(response), "unhandled process service");
        last = call.error();
        return *response;
    }
    template<class T, std::size_t N> void string(Va address, const T (&s)[N]) {
        memory.write(address, s, sizeof(s));
    }
};

void parsing() {
    using Args = std::vector<std::u16string>;
    check(split_command_line(u"").empty(), "empty command");
    check(split_command_line(uR"("C:\Program Files\app.exe" α "two words" "" z)") ==
          Args{uR"(C:\Program Files\app.exe)", u"α", u"two words", u"", u"z"}, "quoted executable/empty argument");
    check(split_command_line(uR"(a.exe "ab""cd" a"b c"d "unterminated x)") ==
          Args{u"a.exe", u"ab\"cd", u"ab cd", u"unterminated x"}, "embedded quote or unterminated argument");
    check(split_command_line(uR"(a.exe a\\\"b c d)") == Args{u"a.exe", u"a\\\"b", u"c", u"d"},
          "odd slash count");
    check(split_command_line(uR"(a.exe a\\\\"b c" d)") == Args{u"a.exe", u"a\\\\b c", u"d"},
          "even slash count");
    check(split_command_line(u"a.exe\t\t\"🍎\"\t^ & |") == Args{u"a.exe", u"🍎", u"^", u"&", u"|"},
          "no shell expansion");
}

void standard(Process& p) {
    auto& m = p.memory;
    constexpr Va in = 0xfffffff6, out = 0xfffffff5, err = 0xfffffff4;
    check(p("GetStdHandle",{in}) == 0x100 && p("GetStdHandle",{out}) == 0x101 &&
          p("GetStdHandle",{err}) == 0x102, "initial standard stream mapping");
    check(p("GetStdHandle",{0}) == UINT64_MAX && p.last == 6 &&
          !p("SetStdHandle",{0,0x101}) && p.last == 6, "invalid standard selector");
    check(p("SetStdHandle",{err,0}) && !p("GetStdHandle",{err}) &&
          p("SetStdHandle",{err,0x1234567887654321}) && p("GetStdHandle",{err}) == 0x1234567887654321 &&
          p("SetStdHandle",{err,0x102}), "standard slot stores null and full-width values without validation");
    check(p("CreatePipe",{outputs,outputs+8,0,0}),"standard redirection pipe");
    const auto reader = m.read<Va>(outputs), writer = m.read<Va>(outputs+8);
    p.string(data,"redirected");
    check(p("SetStdHandle",{out,writer}) && p("SetStdHandle",{in,reader}) &&
          p("WriteFile",{p("GetStdHandle",{out}),data,10,count,0}) && m.read<unsigned>(count) == 10 &&
          p("ReadFile",{p("GetStdHandle",{in}),destination,10,count,0}) && m.read<unsigned>(count) == 10 &&
          m.read<std::array<char,10>>(destination) == m.read<std::array<char,10>>(data),
          "standard byte stream redirection");
    check(p("CloseHandle",{writer}) && p("GetStdHandle",{out}) == writer &&
          !p("WriteFile",{writer,data,1,count,0}) && p.last == 6 && p("CloseHandle",{reader}) &&
          p("SetStdHandle",{in,0x100}) && p("SetStdHandle",{out,0x101}),
          "closing a handle does not mutate a standard slot");
    for (Va handle : {0x100u, 0x101u, 0x102u}) {
        check(p("GetHandleInformation", {handle, count}) && m.read<unsigned>(count) == 1, "standard inherit flag");
        check(p("SetHandleInformation", {handle, 1, 0}) && p("GetHandleInformation", {handle, count}) &&
              !m.read<unsigned>(count), "clear standard inherit flag");
        check(!p("SetHandleInformation", {handle, 4, 4}) && p.last == 87, "invalid standard mask");
        check(p("SetHandleInformation", {handle, 2, 2}) && !p("CloseHandle", {handle}) && p.last == 6,
              "protected standard token");
        check(p("SetHandleInformation", {handle, 2, 0}) && p("CloseHandle", {handle}) &&
              !p("GetHandleInformation", {handle, count}) && p.last == 6, "close guest standard token");
        check(!p("GetFileType", {handle}) && p.last == 6, "closed standard token");
        check(!p(handle == 0x100 ? "ReadFile" : "WriteFile", {handle,data,1,count,0}) && p.last == 6,
              "closed standard stream I/O");
    }
}

void self_process(Process& p) {
    check(!p("OpenProcess",{0x1000,0,0}) && p.last == 87 &&
          !p("OpenProcess",{0x1000,0,0xfffffff0}) && p.last == 87,
          "process lookup is limited to this guest and its children");
    const auto self = p("OpenProcess",{0x1000,1,1});
    check(self && self != UINT64_MAX && p("GetProcessId",{self}) == 1 &&
          p("GetProcessId",{UINT64_MAX}) == 1 && p("GetExitCodeProcess",{self,count}) &&
          p.memory.read<unsigned>(count) == 259 && p("GetHandleInformation",{self,count}) &&
          p.memory.read<unsigned>(count) == 1, "limited query on a real self process token");
    check(p("WaitForSingleObject",{self,0}) == UINT32_MAX && p.last == 5 &&
          !p("TerminateProcess",{self,1}) && p.last == 5 && p("CloseHandle",{self}) &&
          !p("GetProcessId",{self}) && p.last == 6, "self process rights and lifetime");
    const auto sync = p("OpenProcess",{0x100000,0,1});
    check(sync && !p("GetExitCodeProcess",{sync,count}) && p.last == 5 &&
          p("WaitForSingleObject",{sync,0}) == 258 && p("CloseHandle",{sync}),
          "synchronize alone does not grant query access");
}

void pipes(Process& p) {
    auto& m = p.memory;
    check(!p("CreatePipe", {outputs, 0x13fff, attributes, 0}) && p.last == 998, "invalid handle buffer");
    check(!p("CreatePipe", {outputs, outputs, 0, 0}) && p.last == 87, "aliased handles leak a pipe end");
    check(!p("CreatePipe", {outputs + 4, outputs, 0, 0}) && p.last == 87, "overlapping handle outputs");
    check(p("CreatePipe", {outputs, outputs + 8, attributes, 0}), "pipe creation");
    const auto read = m.read<Va>(outputs), write = m.read<Va>(outputs + 8);
    check(read != write && read >= 0x40000 && write < 0x50000, "pipe token range");
    check(p("GetFileType", {read}) == 3 && p("GetFileType", {write}) == 3, "FILE_TYPE_PIPE");
    check(p("GetHandleInformation", {read, count}) && m.read<unsigned>(count) == 1, "inherit bit missing");
    check(p("SetHandleInformation", {read, 1, 0}) &&
          p("GetHandleInformation", {read, count}) && !m.read<unsigned>(count), "inherit bit clear");
    check(p("PeekNamedPipe", {read, destination, 2, count, count + 4, count + 8}) &&
          !m.read<unsigned>(count) && !m.read<unsigned>(count + 4), "nonblocking empty peek");
    p.string(data, "pipe");
    check(p("WriteFile", {write, data, 4, count, 0}) && m.read<unsigned>(count) == 4, "write pipe");
    check(!p("WriteFile", {read, data, 4, count, 0}) && p.last == 5, "write to reader");
    check(p("PeekNamedPipe", {read, destination, 2, count, count + 4, count + 8}) &&
          m.read<unsigned>(count) == 2 && m.read<unsigned>(count + 4) == 4 &&
          m.read<std::uint16_t>(destination) == 0x6970, "peek bytes");
    check(!p("ReadFile", {read, 0x13fff, 2, count, 0}) && p.last == 998, "invalid destination");
    check(p("ReadFile", {read, destination, 8, count, 0}) && m.read<unsigned>(count) == 4 &&
          Call(m, {}).narrow(destination) == "pipe", "peek consumed pipe bytes");

    // A blocked ReadFile cannot monopolize the process handle table.
    std::array<Va, 5> args{read, destination, 8, count + 4, 0};
    std::optional<Va> result;
    std::thread reader([&] {
        Call call(m, args);
        result = p.api.dispatch("ReadFile", call);
    });
    check(p("WriteFile", {write, data, 4, count, 0}), "write to blocked reader");
    reader.join();
    check(result == 1 && m.read<unsigned>(count + 4) == 4, "blocked read did not complete");
    check(p("SetHandleInformation", {write, 2, 2}) &&
          !p("CloseHandle", {write}) && p.last == 6 &&
          p("SetHandleInformation", {write, 2, 0}), "protected pipe end");
    check(p("CloseHandle", {write}), "writer close");
    check(!p("PeekNamedPipe", {read, 0, 0, 0, count, 0}) && p.last == 109, "peek after writer close");
    check(!p("ReadFile", {read, destination, 8, count, 0}) && p.last == 109 && !m.read<unsigned>(count),
          "broken pipe at EOF");
    check(p("CloseHandle", {read}) && !p("CloseHandle", {read}) && p.last == 6, "read handle reuse");
    check(p("CreatePipe", {outputs, outputs + 8, 0, 0}), "second pipe");
    check(p("CloseHandle", {m.read<Va>(outputs)}), "second pipe close");
    check(!p("WriteFile", {m.read<Va>(outputs + 8), data, 4, count, 0}) && p.last == 109, "SIGPIPE handling");
    check(p("CloseHandle", {m.read<Va>(outputs + 8)}), "close broken pipe");
    check(p("CreatePipe", {outputs, outputs + 8, 0, 0}), "nonblocking pipe");
    const auto rx = m.read<Va>(outputs), tx = m.read<Va>(outputs + 8);
    m.write(count + 4, 1u);
    check(p("SetNamedPipeHandleState", {rx, count + 4, 0, 0}) &&
          p("SetNamedPipeHandleState", {tx, count + 4, 0, 0}), "PIPE_NOWAIT");
    check(!p("SetNamedPipeHandleState", {tx, 0x13fff, 0, 0}) && p.last == 998,
          "pipe state pointer checked");
    constexpr Va payload = 0x12000;
    unsigned sent = 0, received = 0;
    for (unsigned i = 0; i < 2048; ++i) {
        check(p("WriteFile", {tx, payload, 8192, count, 0}), "nonblocking write");
        const auto n = m.read<unsigned>(count);
        if (!n) break;
        sent += n;
    }
    check(sent && !m.read<unsigned>(count), "full pipe must return without waiting");
    while (p("ReadFile", {rx, payload, 8192, count, 0})) {
        const auto n = m.read<unsigned>(count);
        check(n && n <= sent - received, "short byte-pipe read");
        received += n;
    }
    check(p.last == 232 && sent == received && !m.read<unsigned>(count), "read until ERROR_NO_DATA");
    check(p("CloseHandle", {tx}) && !p("ReadFile", {rx, payload, 8192, count, 0}) && p.last == 109 &&
          p("CloseHandle", {rx}), "nonblocking EOF distinct from empty pipe");
    // More pairs than the default Darwin per-process soft descriptor limit.
    for (unsigned i = 0; i < 256; ++i) {
        check(p("CreatePipe", {outputs, outputs + 8, 0, 0}) &&
              p("CloseHandle", {m.read<Va>(outputs)}) &&
              p("CloseHandle", {m.read<Va>(outputs + 8)}), "pipe descriptor recycling");
    }
}

void named_pipes(Process& p) {
    auto& m = p.memory;
    constexpr Va invalid = UINT64_MAX;
    p.string(command,R"(\\?\pipe\uv\Transmute-local)");
    p.string(startup,uR"(\\.\PIPE\UV\transmute-LOCAL)");
    const auto server = p("CreateNamedPipeA",{command,0x400c0003,0,1,4096,4096,0,0});
    check(server != invalid && p("GetFileType",{server}) == 3, "named duplex server");
    check(p("CreateNamedPipeW",{startup,0x40080003,0,1,4096,4096,0,0}) == invalid &&
          p.last == 5, "first instance flag");
    check(p("WaitNamedPipeW",{startup,1}), "waiting server");
    auto client = p("CreateFileW",{startup,0xc0000000,0,attributes,3,0,0});
    check(client != invalid && p("GetHandleInformation",{client,count}) && m.read<unsigned>(count) == 1,
          "inheritable pipe client");
    check(!p("ConnectNamedPipe",{server,outputs}) && p.last == 535, "early connection");
    check(p("CreateFileA",{command,0xc0000000,0,0,3,0,0}) == invalid && p.last == 231,"busy server");
    check(!p("WaitNamedPipeW",{startup,1}) && p.last == 121,"pipe wait bound");
    p.string(data,"abcde");
    m.write(outputs,std::array<Va,4>{});
    check(!p("ReadFile",{server,destination,5,count,outputs}) && p.last == 997 &&
          m.read<Va>(outputs) == 0x103 && !m.read<unsigned>(count),"pending asynchronous read");
    check(!p("GetOverlappedResult",{server,outputs,count,0}) && p.last == 996,"incomplete read");
    check(p("WriteFile",{client,data,5,count,0}) && m.read<unsigned>(count) == 5,"client send");
    check(p("GetOverlappedResult",{server,outputs,count,1}) && m.read<unsigned>(count) == 5 &&
          m.read<unsigned>(destination) == 0x64636261 && m.read<char>(destination+4) == 'e',"read completion");
    p.string(data,"xyz");
    check(p("WriteFile",{server,data,3,count,outputs}) && m.read<unsigned>(count) == 3 &&
          p("ReadFile",{client,destination,3,count,0}) && m.read<unsigned>(count) == 3 &&
          m.read<char>(destination) == 'x' && m.read<char>(destination+2) == 'z',"reverse pipe transfer");
    check(!p("ReadFile",{server,destination,5,count,outputs}) && p.last == 997 &&
          p("CancelIoEx",{server,outputs}) && !p("GetOverlappedResult",{server,outputs,count,1}) &&
          p.last == 995 && m.read<unsigned>(outputs) == 0xc0000120u && !m.read<unsigned>(count),
          "cancelled asynchronous read");
    check(!p("CancelIoEx",{server,outputs}) && p.last == 1168,"cancel unknown request");
    check(!p("ReadFile",{server,0x13fff,2,count,outputs}) && p.last == 998,"bad read range");
    check(!p("WriteFile",{server,data,3,count,0x13ff0}) && p.last == 998,"bad overlap");
    check(p("CloseHandle",{client}) && p("CloseHandle",{server}) &&
          p("CreateFileW",{startup,0xc0000000,0,0,3,0,0}) == invalid && p.last == 2,"named pipe lifetime");
    m.write(startup,std::array<unsigned,26>{104}); // the pipe name was here
}

void pipe_completions(Process& p) {
    auto& m = p.memory;
    constexpr Va invalid = UINT64_MAX;
    constexpr Va overlap = 0x12100, second = 0x12200, key = 0x12300, done = 0x12320, entries = 0x12400;
    p.string(command,R"(\\.\pipe\iocp)");
    const auto server = p("CreateNamedPipeA",{command,0x40000003,0,1,4096,4096,0,0});
    const auto port = p("CreateIoCompletionPort",{server,0,0x12345678,1});
    auto packet = [&](Va request, unsigned bytes, unsigned error = 0) {
        const auto ok = p("GetQueuedCompletionStatus",{port,count,key,done,1000});
        check(ok == !error && (!error || p.last == error) && m.read<unsigned>(count) == bytes &&
              m.read<Va>(key) == 0x12345678 && m.read<Va>(done) == request, "named completion packet");
    };
    check(server != invalid && port && !p("ConnectNamedPipe",{server,overlap}) && p.last == 997,
          "pending connect");
    const auto client = p("CreateFileA",{command,0xc0000000,0,0,3,0,0});
    check(client != invalid,"queued client connect");
    packet(overlap,0);
    check(!p("ReadFile",{server,0,0,0,overlap}) && p.last == 997, "zero-byte pipe read did not wait");
    p.string(data,"message");
    check(p("WriteFile",{client,data,7,count,0}),"send to zero-byte reader");
    packet(overlap,0);
    check(p("ReadFile",{server,destination,7,count,overlap}) && m.read<unsigned>(count) == 7 &&
          m.read<char>(destination+6) == 'e',"readiness probe consumed data");
    packet(overlap,7);
    const auto event = p("CreateEventW",{0,1,1,0});
    m.write(overlap+24,event | 1);
    check(event && !p("ReadFile",{server,destination,4,count,overlap}) && p.last == 997 &&
          p("WaitForSingleObject",{event,0}) == 258,"pending I/O resets a manual event");
    check(p("WriteFile",{client,data,4,count,0}) && !p("WaitForSingleObject",{event,1000}) &&
          p("GetOverlappedResult",{server,overlap,count,0}) && m.read<unsigned>(count) == 4 &&
          !p("GetQueuedCompletionStatus",{port,count,key,done,0}) && p.last == 258,
          "low event bit suppresses IOCP but preserves event signal");
    m.write(overlap+24,event);
    check(!p("ReadFile",{server,destination,4,count,overlap}) && p.last == 997 &&
          p("WaitForSingleObject",{event,0}) == 258 &&
          p("CancelIoEx",{server,overlap}) && !p("WaitForSingleObject",{event,1000}),
          "cancellation signals event");
    packet(overlap,0,995);
    check(p("CloseHandle",{event}) && !p("ReadFile",{server,destination,4,count,overlap}) && p.last == 6,
          "stale OVERLAPPED event");
    m.write(overlap+24,Va{});
    check(p("SetFileCompletionNotificationModes",{server,3}) && p("WriteFile",{server,data,7,count,overlap}) &&
          !p("GetQueuedCompletionStatus",{port,count,key,done,0}) && p.last == 258,"skip immediate completion");
    check(p("ReadFile",{client,destination,7,count,0}) && p("FlushFileBuffers",{server}),"server flush");
    check(!p("ReadFile",{server,destination,3,0,overlap}) && p.last == 997 &&
          !p("ReadFile",{server,destination+3,4,0,second}) && p.last == 997 &&
          !p("ReadFile",{server,destination+8,1,0,second}) && p.last == 87 &&
          p("CancelIoEx",{server,second}),"cancel by OVERLAPPED");
    packet(second,0,995);
    check(p("WriteFile",{client,data,3,count,0}),"complete remaining read");
    packet(overlap,3);
    check(!p("ReadFile",{server,destination,4,count,overlap}) && p.last == 997 &&
          !p("ReadFile",{server,destination+4,4,count,second}) && p.last == 997 && p("CancelIo",{server}) &&
          p("GetQueuedCompletionStatusEx",{port,entries,2,count,1000,0}) && m.read<unsigned>(count) == 2 &&
          m.read<Va>(entries+8) == overlap && m.read<Va>(entries+16) == 0xc0000120 &&
          m.read<Va>(entries+40) == second && m.read<Va>(entries+48) == 0xc0000120,
          "cancel caller's operations and inspect both NT statuses");
    check(!p("ReadFile",{server,destination,4,count,overlap}) && p.last == 997 &&
          p("CloseHandle",{client}), "read across pipe close");
    packet(overlap,0,109);
    check(p("DisconnectNamedPipe",{server}) && !p("ConnectNamedPipe",{server,overlap}) && p.last == 997 &&
          p("CloseHandle",{server}),"cancel connection at last close");
    packet(overlap,0,995);
    check(p("CloseHandle",{port}),"close completion port");
}

void jobs(Process& p) {
    auto& m = p.memory;
    constexpr Va limits = 0x12100, result = 0x12200;
    m.write(result,std::array<Va,3>{});
    const auto defaults = p("CreateJobObjectW",{result,0});
    check(defaults && p("GetHandleInformation",{defaults,count}) && !m.read<unsigned>(count) &&
          p("CloseHandle",{defaults}),"zeroed default job attributes");
    const auto job = p("CreateJobObjectW",{attributes,0});
    check(job && p("GetHandleInformation",{job,count}) && m.read<unsigned>(count) == 1, "anonymous inheritable job");
    check(p("IsProcessInJob",{UINT64_MAX,0,result}) && !m.read<unsigned>(result), "self outside guest jobs");
    check(!p("AssignProcessToJobObject",{job,0x1234}) && p.last == 6, "assign rejects a non-process handle");
    check(!p("TerminateProcess",{UINT64_MAX,99}) && p.last == 5, "cannot terminate host through a guest process token");
    m.write(limits+16,0x8000u);
    check(!p("SetInformationJobObject",{job,9,limits,144}) && p.last == 87, "unknown extended limit flag");
    m.write(limits+16,0x3800u);
    check(!p("SetInformationJobObject",{job,9,limits,143}) && p.last == 24 &&
          !p("SetInformationJobObject",{job,9,0x13ff0,144}) && p.last == 998 &&
          p("SetInformationJobObject",{job,9,limits,144}), "extended limit size and access");
    check(p("DuplicateHandle",{UINT64_MAX,job,UINT64_MAX,outputs,4,0,0}),"job duplicate query only");
    const auto copy = m.read<Va>(outputs);
    check(!p("SetInformationJobObject",{copy,9,limits,144}) && p.last == 5 &&
          p("CloseHandle",{job}) && p("QueryInformationJobObject",{copy,9,result,144,count}) &&
          m.read<unsigned>(count) == 144 && m.read<unsigned>(result+16) == 0x3800,
          "job state persists until last handle");
    check(p("CloseHandle",{copy}) && !p("QueryInformationJobObject",{copy,9,result,144,count}) && p.last == 6,
          "stale job handle");
}

void assigned_jobs(Process& p, const fs::path& prefix) {
    // The test executable is also the native child. The header exists only
    // to exercise the launcher's independent PE32+ gate before posix_spawn.
    std::array<unsigned char,90> header{};
    header[0] = 'M'; header[1] = 'Z'; header[60] = 64;
    header[64] = 'P'; header[65] = 'E'; header[68] = 0x64; header[69] = 0x86;
    header[86] = 2; header[88] = 0x0b; header[89] = 2;
    std::ofstream(prefix / "job-child.exe",std::ios::binary).write(
        reinterpret_cast<char*>(header.data()),header.size());
    p.string(command,u"job-child.exe");
    auto& m = p.memory;
    constexpr Va limits = 0x12100, result = 0x12200;
    m.write(startup+60,0u);
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const auto job = p("CreateJobObjectA",{0,0});
        m.write(limits+16,0x2000u);
        check(job && p("SetInformationJobObject",{job,9,limits,144}) &&
              p("CreateProcessW",{command,0,0,0,0,0,0,0,startup,process_info}),"start assigned child");
        auto child = m.read<Va>(process_info), thread = m.read<Va>(process_info+8);
        const auto id = m.read<unsigned>(process_info+16);
        const auto other = p("OpenProcess",{0x1000,0,id});
        check(id > 1 && other && other != child && p("GetProcessId",{child}) == id &&
              p("GetProcessId",{other}) == id && p("GetExitCodeProcess",{other,result}) &&
              m.read<unsigned>(result) == 259 && !p("TerminateProcess",{other,9}) && p.last == 5 &&
              p("WaitForSingleObject",{other,0}) == UINT32_MAX && p.last == 5,
              "opening a launched child checks access independently");
        check(!p("AssignProcessToJobObject",{job,thread}) && p.last == 6 &&
              p("AssignProcessToJobObject",{job,child}) && p("IsProcessInJob",{child,job,result}) &&
              m.read<unsigned>(result) == 1 && p("IsProcessInJob",{child,0,result}) && m.read<unsigned>(result) == 1,
              "only the guest child belongs to job");
        constexpr Va vector = 0x12c00, registration = 0x12f00;
        const auto event = p("CreateEventW",{0,0,1,0});
        m.write(vector,std::array<Va,2>{child,event});
        check(event && p("WaitForMultipleObjects",{2,vector,1,0}) == 258 &&
              p("WaitForMultipleObjectsEx",{2,vector,0,0,1}) == 1 &&
              p("WaitForSingleObject",{event,0}) == 258,"mixed wait-all preserves unsatisfied event state");
        check(p("SignalObjectAndWait",{event,child,0,0}) == 258 && !p("WaitForSingleObject",{event,0}),
              "signal guest event and wait on child");
        m.write(vector+8,child);
        check(p("WaitForMultipleObjects",{2,vector,0,0}) == UINT32_MAX && p.last == 87,
              "mixed wait rejects duplicate tokens");
        check(p("DuplicateHandle",{UINT64_MAX,child,UINT64_MAX,outputs,0x400,0,0}),"child query-only handle");
        const auto limited = m.read<Va>(outputs);
        m.write(vector+8,limited);
        check(p("WaitForMultipleObjects",{2,vector,0,0}) == UINT32_MAX && p.last == 5 &&
              p("CloseHandle",{limited}) && p("WaitForMultipleObjects",{2,vector,0,0}) == UINT32_MAX && p.last == 6,
              "child wait requires synchronize and a live token");
        m.write(vector+8,event);
        check(p("RegisterWaitForSingleObject",{registration,child,0x1234,0x5678,2000,8}),
              "register child process exit wait");
        if (attempt == 0) {
            check(p("DuplicateHandle",{UINT64_MAX,job,UINT64_MAX,outputs,0,0,2}) &&
                  p("CloseHandle",{job}) && p("WaitForSingleObject",{child,2}) == 258 &&
                  p("CloseHandle",{m.read<Va>(outputs)}),"terminate on last job handle only");
        } else if (attempt == 1) {
            check(p("TerminateJobObject",{job,0x98765432}),"terminate assigned child");
        } else {
            check(p("TerminateProcess",{child,0x98765432}),"terminate child by process handle");
        }
        check(!p("WaitForMultipleObjects",{2,vector,0,3000}) && p("SetEvent",{event}) &&
              !p("WaitForMultipleObjects",{2,vector,1,0}) && p("WaitForSingleObject",{event,0}) == 258 &&
              p("CloseHandle",{event}),"child wake and atomic wait-all consume only the event");
        check(!p("WaitForSingleObject",{child,3000}) && p("GetExitCodeProcess",{child,result}) &&
              m.read<unsigned>(result) == (attempt ? 0x98765432u : 0xc0000001u) &&
              !p("TerminateProcess",{child,12}) && p.last == 5,
              "32-bit job termination code and stale child protection");
        const auto due = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (p.callbacks.load() != attempt+1 && std::chrono::steady_clock::now() < due)
            std::this_thread::yield();
        check(p.callbacks.load() == attempt+1 &&
              p("UnregisterWaitEx",{m.read<Va>(registration),UINT64_MAX}),"registered completion exactly once");
        check(p("CloseHandle",{thread}) && p("CloseHandle",{child}) && (!attempt || p("CloseHandle",{job})) &&
              p("GetExitCodeProcess",{other,result}) && m.read<unsigned>(result) ==
                  (attempt ? 0x98765432u : 0xc0000001u) && p("CloseHandle",{other}),
              "close assigned child handles");
    }
}

struct Completion {
    Va result;
    unsigned error;
};

void cancellation(const fs::path& prefix) {
    {
        Cancellation stop;
        unsigned signals{};
        { Cancellation::Wake withdrawn(stop,[&] { signals+=100; }); }
        Cancellation::Wake first(stop,[&] { ++signals; });
        Cancellation::Wake second(stop,[&] { ++signals; });
        stop.request_stop();
        stop.request_stop();
        check(stop.stop_requested() && signals==2,"missed, withdrawn or duplicate cancellation");
        Cancellation::Wake late(stop,[&] { ++signals; });
        check(signals==3,"registration after cancellation must wake immediately");
    }
    // All operations are bounded by a cooperating peer even on regression.
    using namespace std::chrono_literals;
    for (unsigned kind=0; kind<3; ++kind) {
        Process p(prefix);
        auto& m = p.memory;
        const bool reader = kind == 0, writer = kind == 1;
        Va target{}, peer{};
        if (reader || writer) {
            check(p("CreatePipe",{outputs,outputs+8,0,0}),"create cancellation pipe");
            const auto rx = m.read<Va>(outputs), tx = m.read<Va>(outputs+8);
            target = reader ? rx : tx;
            peer = reader ? tx : rx;
            if (writer) m.map(0x20000,2u<<20,Read|Write);
        } else {
            p.string(command,u"job-child.exe");
            check(p("CreateProcessW",{command,0,0,0,0,0,0,0,startup,process_info}),"start interruptible child");
            target = m.read<Va>(process_info);
        }
        auto request = std::async(std::launch::async,[&] {
            std::array<Va,5> args{target,reader ? data : 0x20000,writer ? 2u<<20 : 1,count,0};
            if (!reader && !writer) args[1] = UINT32_MAX;
            Call c(m,args);
            auto response = p.api.dispatch(reader ? "ReadFile" : writer ? "WriteFile" : "WaitForSingleObject",c);
            check(bool(response),"missing cancellation service");
            return Completion{*response,c.error()};
        });
        check(request.wait_for(10ms) == std::future_status::timeout,"request did not block");
        const auto start = std::chrono::steady_clock::now();
        p.api.request_stop();
        const auto ready = request.wait_for(500ms) == std::future_status::ready;
        if (peer) p("CloseHandle",{peer});
        else p("TerminateProcess",{target,41});
        const auto completion = request.get();
        check(ready && completion.error == 995 && completion.result == (peer ? 0u : UINT32_MAX),
              reader ? "empty synchronous ReadFile did not cancel" :
              writer ? "saturated synchronous WriteFile did not cancel" : "child wait did not cancel");
        const auto latency = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count();
        std::printf("cancel_%s_us=%.1f\n",reader ? "read" : writer ? "write" : "child",latency);
    }
}

void failures(Process& p, const fs::path& prefix) {
    auto create = [&]() { return p("CreateProcessW", {0, command, 0, 0, 1, 0, 0, 0, startup, process_info}); };
    p.string(command, u"missing.exe");
    check(!create() && p.last == 2, "missing child");
    p.string(command, uR"(..\host.exe)");
    check(!create() && p.last == 2, "parent of the root directory");
    std::ofstream(prefix / "broken.exe") << "not a PE";
    p.string(command, u"broken.exe");
    check(!create() && p.last == 193, "non-PE child");
    std::array<char, 128> header{};
    header[0] = 'M'; header[1] = 'Z'; header[60] = 64;
    header[64] = 'P'; header[65] = 'E'; header[68] = 0x4c; header[69] = 1;
    std::ofstream(prefix / "wow64.exe", std::ios::binary).write(header.data(), header.size());
    p.string(command, u"wow64.exe");
    check(!create() && p.last == 216, "32-bit bootstrapper not detected");
    fs::create_symlink("broken.exe", prefix / "symlink.exe");
    p.string(command, u"symlink.exe");
    check(!create() && p.last == 5, "symlink child not blocked");
    Va token[]{0x10003};
    Call other(p.memory, token);
    check(!p.api.dispatch("ReadFile", other) && !p.api.dispatch("WaitForSingleObject", other),
          "non-process token claimed");
}

} // namespace

int main(int argc, char** argv) try {
    if (argc > 1 && std::string_view(argv[1]) == "--prefix") {
        std::this_thread::sleep_for(std::chrono::seconds(5)); // bounded target for job termination tests
        return 81;
    }
    Scratch scratch(argc > 1 ? fs::path(argv[1]) : fs::current_path());
    const auto prefix = scratch.path / "drive";
    Process p(prefix);
    const auto start = std::chrono::steady_clock::now();
    parsing();
    self_process(p);
    pipes(p);
    failures(p, prefix);
    named_pipes(p);
    pipe_completions(p);
    jobs(p);
    assigned_jobs(p,prefix);
    cancellation(prefix);
    standard(p);
    std::printf("process_pipe_tests_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "process: %s\n", e.what());
    return 1;
}
