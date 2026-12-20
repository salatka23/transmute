#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/process.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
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
    ProcessApi api;
    unsigned last{};
    explicit Process(const fs::path& prefix) : files(prefix), api(files, prefix, Mode::Jit, 1000000) {
        memory.map(0x10000, 4 * page_size, Read | Write);
        memory.write(startup, 104u);
        memory.write(attributes, 24u);
        memory.write(attributes + 16, 1u);
    }
    Va operator()(std::string_view service, std::initializer_list<Va> args) {
        check(ProcessApi::supports(service), "process support table");
        Call call(memory, std::span(args.begin(), args.size()));
        auto response = api.dispatch(service, call);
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
    std::jthread reader([&] {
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

void failures(Process& p, const fs::path& prefix) {
    auto create = [&]() { return p("CreateProcessW", {0, command, 0, 0, 1, 0, 0, 0, startup, process_info}); };
    p.string(command, u"missing.exe");
    check(!create() && p.last == 2, "missing child");
    p.string(command, uR"(..\host.exe)");
    check(!create() && p.last == 5, "escaping child");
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
    Scratch scratch(argc > 1 ? fs::path(argv[1]) : fs::current_path());
    const auto prefix = scratch.path / "drive";
    Process p(prefix);
    const auto start = std::chrono::steady_clock::now();
    parsing();
    pipes(p);
    failures(p, prefix);
    standard(p);
    std::printf("process_pipe_tests_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "process: %s\n", e.what());
    return 1;
}
