#include "win64/abi/call.hpp"
#include "win64/runtime/named_pipes.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>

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

struct Process {
    Memory m;
    NamedPipes pipes{nullptr};
    Process() {
        m.map(attributes,page_size,Read|Write);
        object();
        m.write(timeout,std::int64_t{-500000});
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
    check(p.create(1,3,0x20,duplex,1)==unsupported,"silently converted message semantics");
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
    check(p.create(3,2,0x20,read_only|4)==denied,"mixed instance limits");
    p.m.write(timeout,std::int64_t{-800000});
    check(p.create(2,2,0x20,read_only|4)==denied,"mixed timeouts");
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
} // namespace

int main() try {
    failures();
    directions();
    contention();
} catch (const std::exception& e) {
    std::fprintf(stderr,"nt_pipe: %s\n",e.what());
    return 1;
}
