#include "win64/abi/call.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/files.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;
namespace fs=std::filesystem;
namespace {
constexpr Va attributes=0x10000,name=0x10100,text=0x10200,io=0x11000,out=0x12000,info=0x13000,alloc=0x13400;
constexpr unsigned rw=0xc0000000,read_only=0x80000000,regular=0x60,directory=0x21,sync_access=0x100001;
constexpr Va denied=0xc0000022,invalid=0xc000000d,inaccessible=0xc0000005,not_found=0xc0000034;
constexpr Va invalid_name=0xc0000033,invalid_path=0xc000003b,collision=0xc0000035,unsupported=0xc00000bb;
using Clock=std::chrono::steady_clock;

void check(bool valid,const char* why) {
    if (!valid) throw std::runtime_error(why);
}
struct Scratch {
    fs::path path;
    explicit Scratch(const fs::path& base):path(base/("native-open-"+std::to_string(Clock::now().time_since_epoch().count()))) {
        check(fs::create_directory(path),"create scratch");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(path,ec); }
};

struct Process {
    Memory m;
    Files files;
    FileApi api;
    explicit Process(const fs::path& prefix) : files(prefix),api(files) {
        m.map(attributes,4*page_size,Read|Write);
    }
    Va operator()(std::string_view service,std::initializer_list<Va> args) {
        check(FileApi::supports(service),"missing file service");
        Call call(m,std::span(args.begin(),args.size()));
        call.error(0x456789);
        auto result=api.dispatch(service,call);
        check(result.has_value(),"file API did not claim handle");
        if (service.starts_with("Nt") || service.starts_with("Zw"))
            check(call.error()==0x456789,"NTSTATUS overwrote last error");
        return *result;
    }
    void object(std::u16string_view path,Va root=0,unsigned flags=0x40) {
        // Lay out records literally, independent of the runtime's C++ structures.
        m.write(attributes,std::array<Va,6>{48,root,name,flags,0,0});
        const auto size=std::uint16_t(path.size()*2);
        m.write(name,size);
        m.write(name+2,size);
        m.write(name+8,text);
        m.write(text,path.data(),size);
        m.write(text+size,char16_t(0x2603)); // never a null terminator
        m.write(io,std::array<Va,2>{0xdead,0xbeef});
        m.write(out,Va{0xfafa});
    }
    Va create(unsigned disposition,unsigned access=rw,unsigned options=regular,unsigned share=7,Va allocation=0) {
        return (*this)("NtCreateFile",{out,access,attributes,io,allocation,0x80,share,disposition,options,0,0});
    }
    Va open(unsigned access=rw,unsigned options=regular,unsigned share=7) {
        return (*this)("NtOpenFile",{out,access,attributes,io,share,options});
    }
    Va success(Va status,Va expected) {
        check(status==0 && !m.read<unsigned>(io) && m.read<Va>(io+8)==expected,"wrong native open information");
        const auto handle=m.read<Va>(out);
        check(handle>=0x10000 && handle<0x20000,"not a guest file token");
        return handle;
    }
    void close(Va handle) { check((*this)("CloseHandle",{handle})==1,"close native handle"); }
};

void dispositions(const fs::path& drive) {
    Process p(drive);
    const auto start=Clock::now();
    for (unsigned disposition=0;disposition<=5;++disposition) {
        for (bool existing:{false,true}) {
            const auto leaf=std::to_string(disposition)+(existing?"-exists":"-missing");
            const auto path=drive/leaf;
            if (existing) std::ofstream(path,std::ios::binary)<<"unchanged";
            p.object(u"\\??\\C:\\"+utf16(leaf),0,0x42);
            const auto status=p.create(disposition,rw|0x10000);
            if (!existing && (disposition==1 || disposition==4)) {
                check(status==not_found && !fs::exists(path) && p.m.read<Va>(out)==0xfafa,"opened missing file");
                check(p.m.read<Va>(io+8)==5,"FILE_DOES_NOT_EXIST missing");
            } else if (existing && disposition==2) {
                check(status==collision && fs::file_size(path)==9 && p.m.read<Va>(out)==0xfafa,"clobbered existing file");
                check(p.m.read<Va>(io+8)==4,"FILE_EXISTS missing");
            } else {
                const auto expected=!existing ? 2 : disposition==0 ? 0 : disposition>=4 ? 3 : 1;
                const auto file=p.success(status,expected);
                check(fs::file_size(path)==(expected==1 ? 9 : 0),"disposition changed wrong length");
                check(p("GetHandleInformation",{file,info}) && p.m.read<unsigned>(info)==1,"OBJ_INHERIT");
                check(!p("NtQueryInformationFile",{file,io,info,4,16}) && p.m.read<unsigned>(info)==0x20,
                    "synchronous file mode");
                p.close(file);
            }
        }
    }
    std::printf("12_native_dispositions_us=%.1f\n",std::chrono::duration<double,std::micro>(Clock::now()-start).count());
}

void malformed(const fs::path& drive) {
    Process p(drive);
    auto& m=p.m;
    auto reset=[&]{p.object(u"\\??\\C:\\target");};
    reset();
    check(p("NtCreateFile",{1,rw,attributes,io,0,0,7,2,regular,0,0})==inaccessible,"invalid handle output");
    check(p("NtCreateFile",{out,rw,attributes,1,0,0,7,2,regular,0,0})==inaccessible,"invalid status output");
    check(p("NtCreateFile",{out,rw,1,io,0,0,7,2,regular,0,0})==inaccessible,"invalid object attributes");
    m.write(attributes,24u);
    check(p.create(2)==invalid,"accepted x86 object attributes");
    reset(); m.write(attributes+16,Va{1});
    check(p.create(2)==inaccessible,"bad unicode descriptor");
    reset(); m.write(name+8,Va{1});
    check(p.create(2)==inaccessible,"bad counted characters");
    reset(); m.write(name+2,std::uint16_t(1));
    check(p.create(2)==invalid_name,"length beyond MaximumLength");
    reset(); m.write(name,std::uint16_t(3));
    check(p.create(2)==invalid_name,"odd character length");
    reset(); m.write(attributes+24,0x200u);
    check(p.create(2)==denied,"kernel handle");
    reset(); m.write(attributes+32,Va{1});
    check(p.create(2)==unsupported,"disregarded descriptor");
    reset(); m.write(alloc,UINT64_MAX);
    check(p.create(2,rw,regular,7,alloc)==invalid,"negative allocation");
    check(p.create(2,rw,regular,7,1)==inaccessible,"unreadable allocation");
    check(p.create(2,rw,regular,8)==invalid && p.create(6)==invalid,"invalid disposition or share");
    check(p.create(2,rw,0x70)==invalid && p.create(2,rw,0x61)==invalid,"conflicting options");
    check(p.create(2,1,regular)==invalid && p.create(2,rw,regular|0x1000)==invalid,"missing rights");
    check(p.create(2,rw,regular|0x2000)==unsupported,"opened by file ID");
    check(p("NtCreateFile",{out,rw,attributes,io,0,0,7,2,regular,info,4})==unsupported,"ignored EA");
    check(!fs::exists(drive/"target"),"failed create left a file");
    reset(); m.protect(out,page_size,Read|Write|Guard);
    check(p.create(2)==inaccessible && !fs::exists(drive/"target"),"guard side effects");
    p.close(p.success(p.create(2),2));
}

void confinement(const fs::path& scratch) {
    const auto drive=scratch/"prefix";
    Process p(drive);
    fs::create_directory(scratch/"outside");
    std::ofstream(scratch/"outside/data")<<"123";
    fs::create_directory_symlink(scratch/"outside",drive/"link");
    fs::create_hard_link(scratch/"outside/data",drive/"hard");
    for (auto path:{u"\\??\\C:\\link\\data",u"\\??\\C:\\hard",u"\\??\\C:\\.tRAnsMute\\registry",
                   u"\\??\\C:\\..\\outside\\data",u"\\Device\\HarddiskVolume1\\..\\outside\\data"}) {
        p.object(path);
        check(p.create(5)==denied,"unsafe path");
    }
    for (auto path:{u"/etc/hosts",u"../outside/data",u"C:\\relative",u"\\??\\UNC\\server\\share",
                    u"\\??\\C:/foo",u"\\??\\GLOBALROOT\\Device\\HarddiskVolume1"}) {
        p.object(path);
        check(p.create(5)==invalid_path,"unsupported object namespace");
    }
    p.object(u"\\Device\\HarddiskVolume11\\alias");
    check(p.create(5)==0xc000003a,"device prefix alias");
    p.object(u"\\??\\C:\\dir");
    const auto dir=p.success(p.create(3,sync_access,directory),2);
    p.close(p.success(p.create(3,sync_access,directory),1));
    p.object(u"child",0x9999);
    check(p.create(3)==0xc0000008,"invalid root handle");
    p.object(u"child",dir);
    fs::rename(drive/"dir",drive/"moved");
    fs::create_directory_symlink(scratch/"outside",drive/"dir");
    p.close(p.success(p.create(3),2));
    check(fs::exists(drive/"moved/child") && !fs::exists(scratch/"outside/child"),"root path redirected");
    fs::rename(drive/"moved",scratch/"detached");
    p.object(u"after",dir);
    check(p.create(3)==denied && !fs::exists(scratch/"detached/after"),"detached directory followed");
    p.close(dir);
    check(fs::file_size(scratch/"outside/data")==3,"foreign content modified");
}

void sharing(const fs::path& drive) {
    Process p(drive);
    p.object(u"\\??\\C:\\target");
    const auto h=p.success(p.create(2,rw|0x10000,regular,1),2);
    check(p.open()==0xc0000043,"NT-NT share denial");
    check(p.create(0,rw|0x10000)==0xc0000043,"supersede ignored share-delete");
    p.close(h);
    std::ofstream(drive/"target")<<"same";
    check(p.create(0)==denied && fs::file_size(drive/"target")==4,"supersede requires DELETE");
    check(p.create(4,read_only)==denied && fs::file_size(drive/"target")==4,"overwrite requires write");
    const auto deleting=p.success(p.open(rw|0x10000),1);
    p.m.write(info,std::uint8_t{1});
    check(p("SetFileInformationByHandle",{deleting,4,info,1})==1,"mark deletion");
    check(p.open()==0xc0000056,"NT open missed STATUS_DELETE_PENDING");
    p.close(deleting);
    check(!fs::exists(drive/"target"),"delete pending did not complete");
    p.object(u"\\DosDevices\\C:\\ASYNC");
    const auto asynchronous=p.success(p.create(3,rw,0x40),2);
    check(!p("NtQueryInformationFile",{asynchronous,io,info,4,16}) && !p.m.read<unsigned>(info),
        "async open unexpectedly synchronous");
    p.close(asynchronous);
    p.object(u"\\??\\C:\\async");
    const auto maximum=p.success(p.open(0x02000000),1);
    check(!p("NtQueryInformationFile",{maximum,io,info,4,8}) && p.m.read<unsigned>(info)==0x1f01ff,
        "MAXIMUM_ALLOWED rights");
    p.close(maximum);
    p.object(u"\\??\\C:\\preallocated");
    p.m.write(alloc,Va{65536});
    const auto reserved=p.success(p.create(2,read_only,regular,7,alloc),2);
    check(!p("NtQueryInformationFile",{reserved,io,info,24,5}) && p.m.read<Va>(info)>=65536 &&
        !p.m.read<Va>(info+8),"initial allocation changed the end of file");
    check(!p("WriteFile",{reserved,text,3,info,0}) && fs::file_size(drive/"preallocated")==0,
          "preallocation leaked file write rights");
    p.close(reserved);
}

void competing_create(const fs::path& drive) {
    Process a(drive),b(drive);
    const auto start=Clock::now();
    for (unsigned i=0;i<32;i++) {
        const auto path=u"\\??\\C:\\"+utf16(std::to_string(i));
        a.object(path);
        b.object(path);
        std::atomic<unsigned> entered{};
        Va x=1,y=1;
        auto create=[&](Process& p,Va& status) {
            ++entered;
            while (entered.load()<2) std::this_thread::yield();
            status=p.create(3);
        };
        std::thread second(create,std::ref(b),std::ref(y));
        create(a,x);
        second.join();
        check(!x && !y && a.m.read<Va>(io+8)+b.m.read<Va>(io+8)==3,
              "competing FILE_OPEN_IF did not yield one opened and one created");
        a.close(a.m.read<Va>(out));
        b.close(b.m.read<Va>(out));
    }
    std::printf("32_competing_open_if_ms=%.2f\n",std::chrono::duration<double,std::milli>(Clock::now()-start).count());
}
} // namespace

int main(int argc,char** argv) try {
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    const auto start=Clock::now();
    dispositions(scratch.path/"dispositions");
    malformed(scratch.path/"malformed");
    confinement(scratch.path);
    sharing(scratch.path/"sharing");
    competing_create(scratch.path/"races");
    std::printf("nt_open_tests_ms=%.2f\n",std::chrono::duration<double,std::milli>(Clock::now()-start).count());
    return 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"nt_open: %s\n",e.what());
    return 1;
}
