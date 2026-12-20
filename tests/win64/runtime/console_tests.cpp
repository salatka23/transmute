#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/process.hpp"
#include "win64/runtime/threads.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <future>
#include <stdexcept>

using namespace transmute::win64;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
constexpr Va data=0x10000, result=0x10100, count=0x10200, vector=0x10300;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Scratch {
    fs::path path;
    explicit Scratch(const fs::path& base)
        : path(base/("console-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        check(fs::create_directory(path),"create scratch");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(path,ec); }
};

struct Response { Va value; unsigned error; };
struct Guest {
    Memory memory;
    Files files;
    ProcessApi process;
    ThreadApi threads{[](unsigned,Va,std::span<const Va>) { return 0u; }};
    Va in{},out{};

    explicit Guest(const fs::path& prefix) : files(prefix), process(files,prefix,Mode::Jit,1000000) {
        memory.map(data,page_size,Read|Write);
        threads.bind_waits([this](Va handle,std::function<void()> wake) {
            return process.wait_source(handle,std::move(wake));
        });
        check(call("AllocConsole",{}).value,"allocate console");
        in=call("GetStdHandle",{0xfffffff6}).value;
        out=call("GetStdHandle",{0xfffffff5}).value;
    }

    Response call(std::string_view name, std::initializer_list<Va> args) {
        Call c(memory,std::span(args.begin(),args.size()));
        auto response=process.dispatch(name,c);
        if (!response) response=threads.dispatch(name,c);
        if (!response) throw std::runtime_error("unhandled "+std::string(name));
        return {*response,c.error()};
    }
    void queue(char16_t ch,unsigned repeats=1) {
        std::array<std::uint16_t,10> event{1,0,1,0,std::uint16_t(repeats),0,0,ch,0,0};
        memory.write(data,event);
        check(call("WriteConsoleInputW",{in,data,1,count}).value && memory.read<unsigned>(count)==1,
              "enqueue key event");
    }
};

void screen(Guest& g) {
    constexpr unsigned bottom=24u<<16, right=bottom+79;
    auto& m=g.memory;
    g.memory.write(data,std::array<char16_t,2>{'x','Y'});
    check(g.call("SetConsoleCursorPosition",{g.out,right}).value &&
          g.call("WriteConsoleW",{g.out,data,2,count,0}).value &&
          g.call("ReadConsoleOutputCharacterW",{g.out,result,2,(23u<<16)+79,count}).value &&
          m.read<char16_t>(result)=='x' && m.read<char16_t>(result+2)=='Y',"scrolling wrap");
    check(g.call("SetConsoleMode",{g.out,1}).value && g.call("SetConsoleCursorPosition",{g.out,right}).value &&
          g.call("WriteConsoleW",{g.out,data,2,count,0}).value &&
          g.call("ReadConsoleOutputCharacterW",{g.out,result,2,right,count}).value &&
          m.read<unsigned>(count)==1 && m.read<char16_t>(result)=='Y',"no-wrap last cell");
    m.write(data,std::array<char16_t,5>{'N','a','m','e',0});
    check(g.call("SetConsoleTitleW",{data}).value && g.call("GetConsoleTitleA",{result,5}).value==4 &&
          m.read<std::array<char,5>>(result)==std::array<char,5>{'N','a','m','e',0},"private title");
    check(g.call("SetConsoleOutputCP",{437}).value && g.call("SetConsoleCursorPosition",{g.out,0}).value,
          "OEM output setup");
    m.write<std::uint8_t>(data,0x82);
    check(g.call("WriteConsoleA",{g.out,data,1,count,0}).value &&
          g.call("ReadConsoleOutputCharacterW",{g.out,result,1,0,count}).value &&
          m.read<char16_t>(result)==0xe9,"OEM code page 437");
    check(g.call("WriteConsoleInputW",{g.in,data,0xffffffffu,count}).error==8 &&
          g.call("WriteConsoleW",{g.out,data,0xffffffffu,count,0}).error==8,"event and text budgets");
}

void input(Guest& g) {
    auto& m=g.memory;
    const auto event=g.call("CreateEventW",{0,0,0,0}).value;
    m.write(vector,std::array<Va,2>{event,g.in});
    auto wait=std::async(std::launch::async,[&] { return g.call("WaitForMultipleObjects",{2,vector,0,1500}); });
    check(wait.wait_for(10ms)==std::future_status::timeout,"mixed console wait must block");
    g.queue('a',2);
    check(wait.get().value==1 && g.call("CloseHandle",{event}).value,"key wakes shared wait monitor");
    auto read=std::async(std::launch::async,[&] { return g.call("ReadConsoleW",{g.in,result,8,count+4,0}); });
    const auto pending=read.wait_for(10ms)==std::future_status::timeout;
    g.queue('\r');
    if (read.wait_for(500ms)!=std::future_status::ready) g.process.request_stop();
    check(read.get().value && pending && m.read<unsigned>(count+4)==4 &&
          m.read<std::array<char16_t,4>>(result)==std::array<char16_t,4>{'a','a','\r','\n'},
          "cooked read waits for carriage return even after character arrival");
    check(g.call("SetConsoleMode",{g.in,0}).value,"raw mode");
    g.queue(0x3a9);
    check(g.call("ReadConsoleA",{g.in,result,1,count,0}).value && m.read<std::uint8_t>(result)==0xce &&
          g.call("ReadConsoleA",{g.in,result+1,1,count,0}).value && m.read<std::uint8_t>(result+1)==0xa9,
          "UTF-8 residual bytes across tiny reads");
    g.queue('B',3);
    check(g.call("ReadConsoleW",{g.in,result,2,count,0}).value && m.read<unsigned>(count)==2 &&
          g.call("PeekConsoleInputW",{g.in,result,1,count}).value && m.read<unsigned>(count)==1 &&
          m.read<std::uint16_t>(result+8)==1,"repeat count retained for raw records");
    check(g.call("FlushConsoleInputBuffer",{g.in}).value && g.call("WaitForSingleObject",{g.in,0}).value==258,
          "flushing releases the input-ready state");
}

void cancellation(const fs::path& prefix, bool detach) {
    Guest g(prefix);
    auto blocked=std::async(std::launch::async,[&] { return g.call("ReadConsoleW",{g.in,result,8,count,0}); });
    check(blocked.wait_for(10ms)==std::future_status::timeout,"console read must wait for input");
    const auto before=std::chrono::steady_clock::now();
    if (detach) check(g.call("FreeConsole",{}).value,"detach with pending read");
    else g.process.request_stop();
    const auto ready=blocked.wait_for(500ms)==std::future_status::ready;
    if (!ready) {
        if (detach) g.process.request_stop();
        else g.call("FreeConsole",{});
    }
    const auto completion=blocked.get();
    check(ready && !completion.value && completion.error==995,"blocked console read did not cancel");
    std::printf("console_%s_us=%.1f\n",detach ? "detach" : "cancel",
                std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-before).count());
}
} // namespace

int main(int argc,char** argv) try {
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    const auto start=std::chrono::steady_clock::now();
    Guest guest(scratch.path);
    screen(guest);
    input(guest);
    cancellation(scratch.path,false);
    cancellation(scratch.path,true);
    std::printf("console_us=%.1f\n",std::chrono::duration<double,std::micro>(
        std::chrono::steady_clock::now()-start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"console: %s\n",e.what());
    return 1;
}
