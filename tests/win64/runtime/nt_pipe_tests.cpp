#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/named_pipes.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

using namespace transmute::win64;
namespace {
constexpr Va attributes=0x10000,name=0x10100,text=0x10200,timeout=0x10600;
constexpr Va result=0x10800,output=0x10810,data=0x10900,edge=0x11000;
constexpr unsigned invalid=0xc000000d,denied=0xc0000022,unsupported=0xc00000bb,violation=0xc0000005;
constexpr unsigned bad_name=0xc0000033,missing=0xc0000034,no_listener=0xc00000ac,full=0xc00000ab;
constexpr unsigned read_only=0x80000000,write_only=0x40000000,duplex=0xc0000000;
using Clock=std::chrono::steady_clock;

void check(bool good,const char* why) {
    if (!good) throw std::runtime_error(why);
}

struct Scratch {
    std::filesystem::path path{std::filesystem::current_path()/("nt-pipe-"+std::to_string(getpid()))};
    Scratch() { std::filesystem::create_directory(path); }
    ~Scratch() { std::error_code ec; std::filesystem::remove_all(path,ec); }
};
const std::filesystem::path& prefix() {
    static const Scratch scratch;
    return scratch.path;
}

// Each has its own pipes, as a guest process does; all share one prefix.
struct Process {
    Memory m;
    Files files{prefix()};
    NamedPipes pipes{nullptr,files};
    unsigned last{};
    Process() {
        m.map(attributes,page_size,Read|Write);
        object();
        m.write(timeout,std::int64_t{-500000});
        m.write(0x10700,u"\\\\.\\pipe\\tests\\Case-Ω",48);
    }
    void object(std::u16string_view value=u"\\Device\\NamedPipe\\tests\\Case-Ω",Va root=0,unsigned flags=0x40) {
        m.write(attributes,std::array<Va,6>{48,root,name,flags,0,0});
        const auto bytes=static_cast<std::uint16_t>(value.size()*2);
        m.write(name,bytes);
        m.write(name+2,bytes);
        m.write(name+8,text);
        m.write(text,value.data(),bytes);
        m.write(text+bytes,u'!'); // intentionally not NUL terminated
    }
    Va operator()(std::string_view service,std::initializer_list<Va> args) {
        Call c(m,std::span(args.begin(),args.size()));
        c.error(0x2357);
        const auto answer=pipes.dispatch(service,c);
        check(answer.has_value(),"pipe operation not claimed");
        if (service.starts_with("Nt") || service.starts_with("Zw"))
            check(c.error()==0x2357,"NT call changed Win32 last error");
        last=c.error();
        return *answer;
    }
    Va create(unsigned count=1,unsigned share=3,unsigned mode=0x20,unsigned access=duplex,
              unsigned type=0,unsigned completion=0,Va relative=timeout,unsigned disposition=3) {
        return (*this)("ZwCreateNamedPipeFile",{output,access,attributes,result,share,disposition,
                                               mode,type,0,completion,count,4096,8192,relative});
    }
    Va open(unsigned access=duplex,Va iosb=result) {
        return (*this)("NtOpenFile",{iosb+16,access,attributes,iosb,3,0x20});
    }
    Va token(Va iosb=result) const {
        check(!m.read<Va>(iosb),"unreported handle publication error");
        const auto handle=m.read<Va>(iosb+16);
        check(NamedPipes::owns(handle),"not a named pipe token");
        return handle;
    }
    void close(Va handle) { check((*this)("CloseHandle",{handle}),"close pipe"); }
};

void failures() {
    Process p;
    check(p.open()==missing,"nonexistent named pipe");
    check(p.create(0)==invalid && p.create(1,0)==invalid,"bad pipe count or direction");
    check(p.create(1,3,0x30)==invalid && p.create(1,3,0x20,3)==invalid,"synchronous access contract");
    check(p.create(1,3,0x20,duplex,0,2)==invalid,"invalid completion mode");
    check(p.create(1,3,0x20,duplex,0,0,edge-4)==violation,"faulting timeout");
    p.m.write(timeout,Va{100});
    check(p.create()==invalid,"positive relative timeout");
    p.m.write(timeout,std::int64_t{-500000});
    p.m.write(name,std::uint16_t{3});
    check(p.create()==bad_name,"odd counted name length");
    p.object(u"\\??\\pipe\\..\\outside");
    check(p.create()==bad_name,"traversal accepted");
    p.object(u"\\??\\pipe\\forbidden",0,0x200);
    check(p.create()==denied,"kernel handle accepted");
    p.object(u"relative",0x12000);
    check(p.create()==unsupported,"unverified directory root accepted");
    p.object(u"\\??\\pipe\\x");
    p.m.write(name+8,edge-4);
    check(p.create()==violation,"cross-page counted name");
    p.object();
    check(p("NtCreateNamedPipeFile",{result,duplex,attributes,result,3,3,32,0,0,0,1,0,0,0})==invalid,
          "aliased IOSB and output");
    check(p.open()==missing,"failed server left a listening instance");
    check(p.create()==0,"server after malformed requests");
    const auto server=p.token();
    check(p.create()==full,"server instance limit");
    check(p("NtOpenFile",{edge-4,duplex,attributes,result,3,0x20})==violation,"client output fault");
    check(p.open()==0,"fault stole listening endpoint");
    const auto client=p.token();
    check(!p("GetNamedPipeInfo",{server,data,data+4,data+8,edge-3}) && !p.m.read<unsigned>(data),
          "partial pipe metadata publication");
    check(p("NtQueryInformationFile",{client,result,edge-39,40,24})==violation,"pipe info overflow");
    p.close(client);
    check(!p("NtQueryInformationFile",{server,result,data,40,24}) && p.m.read<unsigned>(data+32)==4,
          "closed client state");
    p.close(server);
    check(p("NtQueryInformationFile",{server,result,data,40,24})==0xc0000008,"stale pipe token");
}

void directions() {
    Process p;
    check(p.create(2,2,0x20,read_only|4)==0,"inbound server");
    const auto server=p.token();
    check(p.create(2,1,0x20,write_only)==denied,"mixed instance direction");
    // Only the direction must be the same; the first limit holds for all.
    check(p.create(3,2,0x20,read_only|4)==0,"mixed instance limits");
    p.close(p.token());
    p.m.write(timeout,std::int64_t{-800000});
    check(p.create(2,2,0x20,read_only|4)==0,"mixed timeouts");
    p.close(p.token());
    p.m.write(timeout,std::int64_t{-500000});
    check(p.create(2,2,0x20,read_only|4)==0,"second server");
    const auto other=p.token();
    check(!p("NtQueryInformationFile",{server,result,data,40,24}) && p.m.read<unsigned>(data+4)==0
          && p.m.read<unsigned>(data+12)==2,"inbound instance count");
    p.object(u"\\??\\PIPE\\tests\\CASE-ω");
    check(p.open(read_only)==denied && !p.open(write_only),"one-way client constraints");
    const auto client=p.token();
    p.m.write(data,0x10203040u);
    check(!p("WriteFile",{server,data,4,data+8,0}),"create-instance right enabled write");
    check(p("WriteFile",{client,data,4,data+8,0}),"inbound client write");
    check(!p("NtQueryInformationFile",{server,result,data+16,40,24}) && p.m.read<unsigned>(data+36)==4,
          "inbound pending byte count");
    check(p("ReadFile",{server,data+4,4,data+8,0}) && p.m.read<unsigned>(data+4)==0x10203040,
          "inbound guest bytes");
    p.close(client);
    p.close(other);
    p.close(server);
}

void write(Process& p,Va pipe,std::string_view bytes) {
    p.m.write(data,bytes.data(),bytes.size());
    check(p("WriteFile",{pipe,data,bytes.size(),data+0x80,0}) && p.m.read<unsigned>(data+0x80)==bytes.size(),"pipe write");
}
// The bytes of one ReadFile, and its last error when it returns FALSE.
std::pair<std::string,unsigned> read(Process& p,Va pipe,unsigned size) {
    const auto done=p("ReadFile",{pipe,data+0x100,size,data+0x80,0});
    std::string bytes(p.m.read<unsigned>(data+0x80),0);
    if (!bytes.empty()) p.m.read(data+0x100,bytes.data(),bytes.size());
    return {bytes,done ? 0u : p.last};
}

void messages() {
    Process p;
    check(!p.create(2,3,0x20,duplex,1,0),"message pipe");
    const auto server=p.token();
    check(!p.create(2,3,0x20,duplex,0),"instances of one pipe may differ in type");
    p.close(p.token());
    check(!p.open(),"message client");
    const auto client=p.token();
    // The client starts in byte mode and reads across boundaries.
    write(p,server,"one");
    write(p,server,"two2");
    check(p("PeekNamedPipe",{client,data+0x100,64,data+0x90,data+0x94,data+0x98}) &&
          p.m.read<unsigned>(data+0x90)==3 && p.m.read<unsigned>(data+0x94)==7,"a peek sees one message");
    check(read(p,client,64)==std::pair<std::string,unsigned>{"onetwo2",0},"byte reads join messages");
    p.m.write(data+0xa0,2u);
    check(p("SetNamedPipeHandleState",{client,data+0xa0,0,0}) &&
          p("GetNamedPipeHandleStateW",{client,data+0xa4,0,0,0,0,0}) && p.m.read<unsigned>(data+0xa4)==2,"message read mode");
    write(p,server,"first message");
    write(p,server,"");
    write(p,server,"last");
    check(p("PeekNamedPipe",{client,data+0x100,5,data+0x90,data+0x94,data+0x98}) &&
          p.m.read<unsigned>(data+0x90)==5 && p.m.read<unsigned>(data+0x94)==17 && p.m.read<unsigned>(data+0x98)==8,
          "message peek");
    check(read(p,client,5)==std::pair<std::string,unsigned>{"first",234},"long message");
    check(read(p,client,64)==std::pair<std::string,unsigned>{" message",0},"rest of a message");
    check(read(p,client,64)==std::pair<std::string,unsigned>{"",0},"empty message");
    check(read(p,client,64)==std::pair<std::string,unsigned>{"last",0},"one message per read");
    p.close(server);
    check(read(p,client,64)==std::pair<std::string,unsigned>{"",109},"closed message pipe");
    p.close(client);
}

// A pipe of one process, opened by another one of the same prefix.
void processes() {
    Process a,b;
    check(b.open()==missing && !b("WaitNamedPipeW",{0x10700,1}) && b.last==2,"no process serves the pipe");
    check(!a.create(2,3,0x20,duplex,1),"server process");
    const auto server=a.token();
    check(b.create(2,3,0x20,duplex,1,0,timeout,2)==denied,"exclusive name of another process");
    check(!b.open(),"client process");
    const auto client=b.token();
    check(b.open()==no_listener,"busy pipe of another process");
    write(b,client,"across");
    check(read(a,server,64)==std::pair<std::string,unsigned>{"across",0},"bytes between processes");
    write(a,server,"back");
    check(read(b,client,64)==std::pair<std::string,unsigned>{"back",0},"bytes in the other direction");
    check(a("DisconnectNamedPipe",{server}) && !b("WriteFile",{client,data,4,data+0x80,0}),"disconnect reaches the client");
    b.close(client);
    check(b.open()==no_listener,"nobody listens after a disconnect");
    a.m.write(data+0xa0,1u); // PIPE_NOWAIT
    check(a("SetNamedPipeHandleState",{server,data+0xa0,0,0}) && !a("ConnectNamedPipe",{server,0}) && a.last==536,
          "listening again");
    check(!b.open(),"second client");
    b.close(b.token());
    a.close(server);
    check(b.open()==missing,"last instance closed");
}

void contention() {
    Process p;
    const auto started=Clock::now();
    for (unsigned i=0;i<32;++i) {
        check(!p.create(),"contention server");
        const auto server=p.token();
        std::atomic<unsigned> ready{};
        std::array<Va,2> statuses{};
        std::array<std::exception_ptr,2> failures{};
        auto compete=[&](unsigned index) {
            ++ready;
            while (ready.load()!=2) std::this_thread::yield();
            try { statuses[index]=p.open(duplex,result+32*index); }
            catch (...) { failures[index]=std::current_exception(); }
        };
        std::thread a(compete,0),b(compete,1);
        a.join();
        b.join();
        for (auto e:failures) if (e) std::rethrow_exception(e);
        const auto winner=statuses[0]==0 ? 0u : 1u;
        check(!statuses[winner] && statuses[1-winner]==no_listener,"same instance acquired twice");
        p.close(p.token(result+32*winner));
        p.close(server);
    }
    for (unsigned i=0;i<256;++i) {
        check(!p.create(),"pipe descriptor recycling");
        p.close(p.token());
    }
    std::printf("32 competing client pairs and 256 recycled listeners in %.2f ms\n",
                std::chrono::duration<double,std::milli>(Clock::now()-started).count());
}

// A process that starts to serve pipes while others look for theirs must
// stay reachable: they may not take it for one that has ended.
void starting() {
    std::atomic<bool> done{};
    std::exception_ptr failure;
    std::thread seekers[2];
    for (auto& t : seekers) t=std::thread([&] {
        try {
            Process seeker;
            seeker.object(u"\\??\\pipe\\absent");
            while (!done) check(seeker.open()==missing,"absent pipe");
        } catch (...) { failure=std::current_exception(); }
    });
    unsigned lost=0;
    for (unsigned i=0;i<200;++i) {
        Process server,client;
        if (server.create() || client.open()) ++lost;
    }
    done=true;
    for (auto& t : seekers) t.join();
    if (failure) std::rethrow_exception(failure);
    check(!lost,"a starting server became unreachable");
    std::printf("200 servers started while two clients looked for a pipe\n");
}
} // namespace

int main() try {
    failures();
    directions();
    messages();
    processes();
    contention();
    starting();
} catch (const std::exception& e) {
    std::fprintf(stderr,"nt_pipe: %s\n",e.what());
    return 1;
}
