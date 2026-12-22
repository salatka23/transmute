#include "win64/abi/call.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/files.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <set>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;
namespace fs = std::filesystem;
namespace {
constexpr Va path=0x10000,prefix=0x10400,out=0x10800,edge=0x11000;
constexpr unsigned read_access=0x80000000,write_access=0x40000000,remove_on_close=0x04000000;
using Clock = std::chrono::steady_clock;

void check(bool good,const char* why) {
    if (!good) throw std::runtime_error(why);
}
struct Scratch {
    fs::path directory;
    explicit Scratch(const fs::path& base):directory(base/("reopen-"+std::to_string(Clock::now().time_since_epoch().count()))) {
        check(fs::create_directory(directory),"create scratch");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(directory,ec); }
};

struct Process {
    Files files;
    FileApi api;
    Memory m;
    unsigned error{};
    explicit Process(const fs::path& root):files(root),api(files) {
        m.map(path,page_size,Read|Write);
    }
    Va operator()(std::string_view name,std::initializer_list<Va> args) {
        Call c(m,std::span(args.begin(),args.size()));
        const auto result=api.dispatch(name,c);
        check(result.has_value(),"file service missing");
        error=c.error();
        return *result;
    }
    void name(Va address,const std::u16string& value) {
        m.write(address,value.c_str(),(value.size()+1)*2);
    }
    std::u16string temp(Va& n) {
        n=(*this)("GetTempFileNameW",{path,prefix,0,out});
        check(n && n<=65535,"temporary name number");
        std::u16string result;
        for (Va p=out;const auto c=m.read<char16_t>(p);p+=2) result.push_back(c);
        return result;
    }
    void close(Va handle) { check((*this)("CloseHandle",{handle})==1,"close file"); }
};

void identity(const fs::path& drive,const fs::path& outside) {
    Process p(drive);
    const auto sample=drive/"owned";
    std::ofstream(sample)<<"original";
    p.name(path,u"C:\\owned");
    const auto held=p("CreateFileW",{path,read_access,7,0,3,0,0});
    check(held!=UINT64_MAX,"open sample");
    const auto query=p("ReOpenFile",{held,0,7,0});
    check(query!=UINT64_MAX && p("GetFileSize",{query,0})==8,"metadata-only reopen");
    check(!p("ReadFile",{query,out,1,out+8,0}) && p.error==5,"metadata-only read");
    p.close(query);
    const auto raw=p("ReOpenFile",{held,read_access|write_access,7,0xa0000000});
    check(raw!=UINT64_MAX,"unbuffered write-through reopen");
    check(!p("ReadFile",{raw,out,1,out+512,0}) && p.error==87,"unaligned read size");
    check(!p("SetFilePointerEx",{raw,3,out+512,0}) && p.error==87,"unaligned seek");
    check(p("ReadFile",{raw,out,512,out+512,0}) && p.m.read<unsigned>(out+512)==8,"aligned short read");
    check(!p("WriteFile",{raw,out,512,out+512,0}) && p.error==87,"unaligned short-read cursor");
    p.m.write(out+544,std::array<Va,4>{0,0,1,0});
    check(!p("WriteFile",{raw,out,512,out+512,out+544}) && p.error==87,"unaligned explicit write");
    p.m.write(out+576,Va{9});
    check(p("NtSetInformationFile",{raw,out+600,out+576,8,14})==0xc000000d,"unaligned NT seek");
    check(p("SetFilePointerEx",{raw,512,out+512,0}) && p.m.read<Va>(out+512)==512,"aligned seek");
    check(p("GetFileSize",{raw,0})==8,"rejected write modified file");
    p.close(raw);
    p.files.set_attributes(u"owned",1);
    check(p("ReOpenFile",{held,write_access,7,0})==UINT64_MAX && p.error==5,"read-only write access");
    check(p("ReOpenFile",{held,read_access,7,remove_on_close})==UINT64_MAX && p.error==5,
          "read-only delete-on-close");
    p.files.set_attributes(u"owned",0x80);
    // Retire the guest pathname and put a different inode at the same name.
    // Reopening the moved-out object must not arm deletion on either one.
    fs::rename(sample,outside/"moved");
    std::ofstream(sample)<<"replacement";
    check(p("ReOpenFile",{held,read_access,7,remove_on_close})==UINT64_MAX && p.error==5,
          "reopen followed old path or left prefix");
    p.close(held);
    check(fs::file_size(sample)==11 && fs::file_size(outside/"moved")==8,"wrong object removed");

    p.name(path,u"C:\\Temp");
    const auto folder=p("CreateFileW",{path,read_access,7,0,3,0x02000000,0});
    check(folder!=UINT64_MAX,"open folder");
    check(p("ReOpenFile",{folder,read_access,7,0})==UINT64_MAX && p.error==5,"missing backup semantics");
    const auto other=p("ReOpenFile",{folder,read_access,7,0x02000000});
    check(other!=UINT64_MAX && other!=folder,"reopen folder");
    p.close(folder);
    p.close(other);

    p.name(prefix,u"abc");
    check(!p("GetTempFileNameW",{path,prefix,0,edge-12}) && p.error==998 && fs::is_empty(drive/"Temp"),
          "failed temporary name left a file");
    check(!p("GetTempFileNameW",{path,prefix,0,0}) && fs::is_empty(drive/"Temp"),"null output created file");
    p.name(path,u"C:\\..\\outside");
    check(!p("GetTempFileNameW",{path,prefix,0,out}) && p.error==267,"temporary path escaped prefix");
    p.name(path,u"C:\\Temp");
    Va n;
    const auto first=p.temp(n);
    const auto next=n==65535?1:n+1;
    check(p("GetTempFileNameW",{path,prefix,next,out})==next,"explicit temporary name");
    std::u16string reserved;
    for (Va a=out;const auto c=p.m.read<char16_t>(a);a+=2) reserved.push_back(c);
    auto collision=p.files.open(reserved,write_access,7,1);
    check(collision->write("keep",4)==4,"seed collision");
    const auto retry=p.temp(n);
    check(retry!=first && retry!=reserved && n!=next && collision->size()==4,"collision clobbered saved data");
}

void contend(const fs::path& drive) {
    constexpr unsigned per_client=48;
    std::array<std::set<std::u16string>,2> results;
    std::array<std::exception_ptr,2> errors;
    std::atomic<unsigned> ready{};
    const auto start=Clock::now();
    auto client=[&](unsigned i) {
        ++ready;
        while (ready.load()!=2) std::this_thread::yield();
        try {
            Process p(drive);
            p.name(path,u"C:\\Temp");
            p.name(prefix,u"WiN-prefix");
            for (unsigned j=0;j<per_client;++j) {
                Va n;
                auto name=p.temp(n);
                const auto leaf=utf8(name.substr(8));
                // The number has no leading zeros; the clock chooses the first one.
                char expected[16];
                std::snprintf(expected,sizeof expected,"WiN%X.TMP",unsigned(n));
                check(n && n<65536 && leaf==expected,
                      "prefix truncation or hexadecimal suffix");
                check(fs::file_size(drive/"Temp"/leaf)==0,"missing empty file");
                check(results[i].insert(name).second,"same-process duplicate");
            }
        } catch (...) { errors[i]=std::current_exception(); }
    };
    std::thread a(client,0),b(client,1);
    a.join();
    b.join();
    for (const auto& error:errors) if (error) std::rethrow_exception(error);
    results[0].merge(results[1]);
    check(results[0].size()==2*per_client,"different client received same temp file");
    const auto ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
    std::printf("two clients reserved %zu distinct temporary files in %.2f ms\n",results[0].size(),ms);
}
} // namespace

int main(int argc,char** argv) try {
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    const auto drive=scratch.directory/"drive",outside=scratch.directory/"outside";
    fs::create_directories(drive/"Temp");
    fs::create_directory(outside);
    identity(drive,outside);
    contend(drive);
} catch (const std::exception& e) {
    std::fprintf(stderr,"reopen: %s\n",e.what());
    return 1;
}
