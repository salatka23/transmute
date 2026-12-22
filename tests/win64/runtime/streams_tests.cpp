#include "win64/abi/call.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/process.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <initializer_list>
#include <stdexcept>

using namespace transmute::win64;
namespace fs = std::filesystem;

namespace {
constexpr Va path = 0x10000, mode = 0x10100, data = 0x10200, storage = 0x11000;
constexpr Va failed = ~Va{};

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

struct Scratch {
    fs::path directory;
    explicit Scratch(const fs::path& base) {
        directory = base / ("streams-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        check(fs::create_directory(directory),"create streams scratch directory");
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove_all(directory,ec);
    }
};

struct Process {
    Memory memory;
    Files files;
    VirtualMemory vm{memory};
    FileApi disk{files};
    ProcessApi pipes;
    Streams streams{files,vm};
    explicit Process(const fs::path& prefix) : files(prefix), pipes(files,prefix,Mode::Jit,1000000) {
        memory.map(path,4*page_size,Read|Write);
        streams.bind(disk,pipes,[] { return Va{0x12000}; });
        string(path,u"C:\\файл.bin");
        string(data,"ABC");
    }
    template<class T, std::size_t N> void string(Va address,const T (&value)[N]) {
        memory.write(address,value,sizeof(value));
    }
    Va operator()(std::string_view name,std::initializer_list<Va> args,Va teb = 1) {
        Call c(memory,std::span(args.begin(),args.size()));
        auto response = streams.dispatch(name,c,teb);
        if (!response) response = pipes.dispatch(name,c);
        if (!response) throw std::runtime_error("unhandled "+std::string(name));
        return *response;
    }
};

void descriptor_io(Process& p) {
    auto& m = p.memory;
    const auto first = p("_errno",{},1), second = p("_errno",{},2);
    check(first != second && !m.read<unsigned>(first) && !m.read<unsigned>(second),"per-thread errno cells");
    check(p("_wopen",{path,0x8000}) == failed && m.read<unsigned>(first) == 2 &&
          p("_close",{12345},2) == failed && m.read<unsigned>(second) == 9,"distinct thread failures");
    const auto missing = p("strerror",{2},1), denied = p("strerror",{13},2);
    Call guest(m,{});
    check(missing != denied && guest.narrow(missing) == "No such file or directory" &&
          guest.narrow(denied) == "Permission denied" && guest.wide(p("_wcserror",{9},2)) == u"Bad file descriptor",
          "thread-local CRT error strings");
    const auto messages = p("__sys_errlist",{}), size = p("__sys_nerr",{});
    check(m.read<unsigned>(size) > 42 && guest.narrow(m.read<Va>(messages+9*8)) == "Bad file descriptor",
          "guest errno table bounds and EBADF");
    m.write<Va>(messages+9*8,UINT64_MAX);
    check(guest.narrow(p("strerror",{9},2)) == "Bad file descriptor",
          "guest edits to the legacy table must never become native pointers");
    const auto recycled = p("_errno",{},3);
    m.write<unsigned>(recycled,77);
    p.streams.thread_exit(3);
    check(!m.read<unsigned>(p("_errno",{},3)) && m.read<unsigned>(second)==9,
          "a reused TEB begins with fresh errno and does not reset a live thread");
    check(p("_wopen",{path,0x8000|0x100|0x400|2,0x180}) == 3 &&
          p("_wopen",{path,0x8000|0x100|0x400|2,0x180}) == failed && m.read<unsigned>(first) == 17,
          "exclusive create and EEXIST");
    check(p("_dup2",{3,3}) == 0 && p("_dup2",{3,2048}) == failed &&
          p("_dup2",{3,2047}) == 0,"descriptor table bounds");
    const auto table = p.streams.descriptor_table(m);
    check(m.read<Va>(table) && m.read<Va>(table+63*8),"descriptor table covers last row");
    check(!p("_close",{2047}) && p("_get_osfhandle",{2047}) == failed,"closed last slot");
    p.string(mode,"rb");
    const auto stream = p("_fdopen",{3,mode});
    check(stream && !p("fwrite",{data,1,3,stream}) && p("ferror",{stream}),"read-only stream atop read-write fd");
    check(p("_write",{3,data,3}) == 3 && !p("fclose",{stream}),"underlying descriptor retains access");
    check(m.read<unsigned>(second) == 9,"errno did not leak between guest TEBs");
    check(p("CreatePipe",{storage,storage+8,0,0}),"create process pipe");
    const auto reader = p("_open_osfhandle",{m.read<Va>(storage),0x8000});
    const auto writer = p("_open_osfhandle",{m.read<Va>(storage+8),0x8001});
    check(reader == 3 && writer == 4 && p("_write",{writer,data,3}) == 3 &&
          p("_read",{reader,storage,3}) == 3 && m.read<char>(storage+2) == 'C',
          "standard bridge shares pipe bytes");
    check(!p("_close",{writer}) && !p("_read",{reader,storage,1}) && !p("_close",{reader}),
          "pipe EOF and descriptor ownership");
}

void cooperating_threads(Process& p) {
    using namespace std::chrono_literals;
    for (unsigned kind=0; kind<3; ++kind) {
        check(p("CreatePipe",{storage,storage+8,0,0}),"create blocking pair");
        const auto reader = p("_open_osfhandle",{p.memory.read<Va>(storage),kind ? 0x4000u : 0x8000u});
        const auto writer = p("_open_osfhandle",{p.memory.read<Va>(storage+8),kind ? 0x4001u : 0x8001u});
        p.string(data,"a\nb");
        p.string(mode,"rt");
        const auto input = kind == 2 ? p("_fdopen",{reader,mode}) : 0;
        p.string(mode,"wt");
        const auto output = kind == 2 ? p("_fdopen",{writer,mode}) : 0;
        if (kind == 2) check(input && output && !p("setvbuf",{output,0,0,32}),"buffered pipe streams");
        auto receive = std::async(std::launch::async,[&] {
            return input ? p("fread",{storage,1,2,input},7) : p("_read",{reader,storage,kind ? 2u : 3u},7);
        });
        check(receive.wait_for(10ms) == std::future_status::timeout,"read must wait for bytes");
        auto send = std::async(std::launch::async,[&] {
            if (!output) return p("_write",{writer,data,3},8);
            auto count = p("fwrite",{data,1,3,output},8);
            return p("fflush",{output},8) ? failed : count;
        });
        const auto ready = receive.wait_for(500ms) == std::future_status::ready;
        if (!ready) p.pipes.request_stop();
        const auto sent = send.get(), received = receive.get();
        check(ready && sent == 3 && received == (kind ? 2 : 3) &&
              p.memory.read<char>(storage) == 'a' && p.memory.read<char>(storage+1) == '\n',
              "blocked CRT read must not hold the unrelated writer's table lock");
        if (kind) check(p("_read",{reader,storage,1}) == 1 && p.memory.read<char>(storage) == 'b',
                        "translated residual pipe data");
        check(!p("_close",{reader}) && !p("_close",{writer}),"release both pipe descriptors");
    }
}

void buffering(Process& p, const fs::path& host) {
    p.string(data,"ABC");
    p.string(mode,u"wb");
    auto file = p("_wfopen",{path,mode});
    check(file && !p("setvbuf",{file,storage,0,64}),"enable bounded output buffer");
    check(p("fwrite",{data,1,3,file}) == 3 && fs::file_size(host) == 0 && p("ftell",{file}) == 3,
          "logical cursor precedes host flush");
    check(!p("fflush",{file}) && fs::file_size(host) == 3,"explicit fflush");
    check(p("fwrite",{data,1,3,file}) == 3 && fs::file_size(host) == 3 &&
          !p("fflush",{0}) && fs::file_size(host) == 6,"flush all output");
    check(p("fputc",{'Z',file}) == 'Z' && !p("fclose",{file}),"fclose flush");
    std::ifstream input(host,std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
    check(bytes=="ABCABCZ","host bytes after buffered writes");
    input.close();
    p.string(mode,u"rb");
    file = p("_wfopen",{path,mode});
    check(file && !p("setvbuf",{file,0,0x40,5}) && p("fgetc",{file}) == 'A' &&
          p("ftell",{file}) == 1 && p("_telli64",{p("_fileno",{file})}) == 4,
          "rounded prefetch buffer and logical file position");
    check(!p("setvbuf",{file,storage,0,8}) && p("_telli64",{p("_fileno",{file})}) == 1,
          "another buffer for a stream in use, which goes back to its position");
    check(p("ungetc",{'!',file}) == '!' &&
          !p("ftell",{file}) && p("fread",{data,1,3,file}) == 3 && p.memory.read<char>(data) == '!' &&
          p.memory.read<char>(data+1) == 'B' && p.memory.read<char>(data+2) == 'C',
          "one-character pushback with prefetched input");
    check(!p("fseek",{file,1,1}) && p("fgetc",{file}) == 'B' && p("ftell",{file}) == 5 &&
          !p("fclose",{file}),"signed seek from the logical buffered cursor");
    p.string(mode,u"wb");
    file = p("_wfopen",{path,mode});
    check(file && p("setvbuf",{file,storage,0,1}) == failed && p("setvbuf",{file,storage,3,64}) == failed &&
          !p("setvbuf",{file,0,4,0}) && p("fputc",{'!',file}) == '!' && fs::file_size(host) == 1 &&
          !p("setvbuf",{file,0,0x40,64}) && p("fputc",{'?',file}) == '?' && fs::file_size(host) == 1 &&
          !p("setvbuf",{file,0,4,0}) && fs::file_size(host) == 2 &&
          !p("fclose",{file}),"invalid configurations, unbuffered output and changes in use");
}
} // namespace

int main(int argc,char** argv) try {
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    Process process(scratch.directory);
    const auto started = std::chrono::steady_clock::now();
    descriptor_io(process);
    cooperating_threads(process);
    buffering(process,scratch.directory/"файл.bin");
    std::printf("streams_us=%.1f\n",std::chrono::duration<double,std::micro>(
        std::chrono::steady_clock::now()-started).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"streams error %s\n",e.what());
    return 1;
}
