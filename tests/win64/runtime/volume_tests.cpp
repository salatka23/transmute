#include "win64/abi/call.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/files.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <sys/statvfs.h>

using namespace transmute::win64;
namespace fs = std::filesystem;
namespace {
constexpr Va path=0x10000, iosb=0x10100, out=0x10200, edge=0x11000;
constexpr unsigned tag=0x11223344, invalid_class=0xc0000003, length_mismatch=0xc0000004,
                   fault=0xc0000005, overflow=0x80000005;
using Clock = std::chrono::steady_clock;

void check(bool good,const char* why) {
    if (!good) throw std::runtime_error(why);
}
struct Scratch {
    fs::path directory;
    explicit Scratch(const fs::path& base):directory(base/("volume-"+std::to_string(Clock::now().time_since_epoch().count()))) {
        check(fs::create_directory(directory),"create scratch");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(directory,ec); }
};

void test(const fs::path& root) {
    std::ofstream(root/"owned")<<"123";
    Files files(root);
    FileApi api(files);
    Memory m;
    m.map(path,page_size,Read|Write);
    unsigned error=0;
    auto request=[&](std::string_view name,std::initializer_list<Va> args) {
        Call c(m,std::span(args.begin(),args.size()));
        c.error(tag);
        const auto result=api.dispatch(name,c);
        check(result.has_value(),"file service missing");
        error=c.error();
        return *result;
    };
    constexpr char16_t filename[]=u"C:\\owned";
    m.write(path,filename,sizeof(filename));
    const auto handle=request("CreateFileW",{path,0x80000000,7,0,3,0,0});
    check(handle!=UINT64_MAX,"volume file open");
    check(!request("GetVolumeInformationByHandleW",{handle,out,10,out+32,out+36,edge-3,out+40,10})
          && error==998 && !m.read<Va>(out) && !m.read<Va>(out+32),"short flags partially published record");
    check(!request("GetVolumeInformationW",{0,out,10,out+32,0,0,edge-19,10})
          && error==998 && !m.read<Va>(out) && !m.read<unsigned>(out+32),"short filesystem name partially published");
    check(request("GetCompressedFileSizeW",{path,edge-3})==UINT32_MAX && error==998,"size high DWORD bounds");
    fs::rename(root/"owned",root/"renamed");
    check(request("GetVolumeInformationByHandleW",{handle,0,0,out,0,0,0,0}) && m.read<unsigned>(out)==0x54524e53,
          "rename invalidated handle identity");
    auto expect=[&](unsigned kind,unsigned size,unsigned status,unsigned bytes,Va buffer=out) {
        m.write(iosb,std::array<Va,2>{tag,tag});
        check(request("NtQueryVolumeInformationFile",{handle,iosb,buffer,size,kind})==status,"wrong NTSTATUS");
        check(error==tag && m.read<Va>(iosb)==status && m.read<Va>(iosb+8)==bytes,"wrong IOSB or Win32 error");
    };
    expect(0,64,invalid_class,0);
    expect(0xffffffff,64,invalid_class,0);
    expect(1,36,fault,0,edge-35);
    check(request("NtQueryVolumeInformationFile",{handle,edge-15,out,30,5})==fault,"IOSB bounds");
    struct statvfs stats{};
    check(!statvfs(root.c_str(),&stats),"native capacity");
    const Va bytes_per_block=stats.f_frsize ? stats.f_frsize : stats.f_bsize;
    const Va capacity=bytes_per_block*stats.f_blocks;
    const auto start=Clock::now();
    unsigned probes=0;
    for (unsigned kind : {1u,3u,4u,5u,7u}) {
        // Independent Win64 sizeof minima and counted, unterminated UTF-16 lengths.
        const unsigned length=kind==1?36:kind==3?24:kind==4?8:kind==5?30:32;
        const unsigned minimum=kind==1?24:kind==5?16:length;
        for (unsigned n=0;n<=length+1;++n) {
            const unsigned written=n<minimum?0:std::min(n,length);
            m.write(out+written,tag);
            expect(kind,n,n<minimum?length_mismatch:n<length?overflow:0,written);
            check(m.read<unsigned>(out+written)==tag,"query overran record");
            ++probes;
            if (n<length) continue;
            if (kind==1) check(m.read<unsigned>(out+8)==0x54524e53 && m.read<unsigned>(out+12)==18
                               && !m.read<std::uint16_t>(out+16),"volume name and serial");
            if (kind==5) check(m.read<unsigned>(out)==6 && m.read<unsigned>(out+4)==255
                               && m.read<unsigned>(out+8)==18,"filesystem flags");
            if (kind==4) check(m.read<unsigned>(out)==7 && m.read<unsigned>(out+4)==0,"virtual disk characteristics");
            if (kind==3 || kind==7) {
                const auto sectors=m.read<unsigned>(out+length-8);
                const auto sector_size=m.read<unsigned>(out+length-4);
                const auto total=m.read<Va>(out);
                check(sector_size==512 && sectors*sector_size==bytes_per_block
                      && total*bytes_per_block==capacity,"volume size units");
                check(m.read<Va>(out+8)<=total && (kind==3 || m.read<Va>(out+16)<=total),"free space bounds");
            }
        }
    }
    const auto micros=std::chrono::duration<double,std::micro>(Clock::now()-start).count();
    check(request("CloseHandle",{handle}),"close volume source");
    check(!request("GetVolumeInformationByHandleW",{handle,0,0,0,0,0,0,0}) && error==6,"stale handle accepted");
    std::printf("%u volume record sizes checked in %.2f us\n",probes,micros);
}
} // namespace

int main(int argc,char** argv) try {
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    test(scratch.directory);
} catch (const std::exception& e) {
    std::fprintf(stderr,"volume: %s\n",e.what());
    return 1;
}
