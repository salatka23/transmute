#include "win64/abi/call.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/files.hpp"

#include <spawn.h>
#include <sys/wait.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <latch>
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

constexpr Va path = 0x11000, path2 = 0x11200, data = 0x12000, result = 0x13000, count = 0x13400;
constexpr Va overlap = 0x13500;
constexpr Va read_only = 0x80000000u, rw = 0xc0000000u;
constexpr Va invalid = UINT64_MAX;
constexpr Va jan_2024 = 133485408000000000ULL; // 2024-01-01 00:00:00 UTC, Monday

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

struct Scratch {
    fs::path path;
    explicit Scratch(const fs::path& base) {
        path = base / ("win64-api-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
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
    FileApi api;
    unsigned last{};
    explicit Process(const fs::path& prefix) : files(prefix), api(files) {
        memory.map(0x10000, 4 * page_size, Read | Write);
    }
    Va operator()(std::string_view name, std::initializer_list<Va> args) {
        check(FileApi::supports(name), "API missing from support table");
        Call call(memory, std::span(args.begin(), args.size()));
        auto response = api.dispatch(name, call);
        if (!response) throw std::runtime_error("unhandled " + std::string(name));
        last = call.error();
        return *response;
    }
    template<class T, std::size_t N> void string(Va address, const T (&s)[N]) {
        memory.write(address, s, sizeof(s));
    }
};

void handle_metadata(const fs::path& prefix) {
    Process p(prefix);
    auto& m=p.memory;
    constexpr auto get="GetFileInformationByHandleEx", set="SetFileInformationByHandle";
    p.string(path,u"C:\\Case-雪");
    const auto h=p("CreateFileW",{path,rw,7,0,2,0,0});
    check(h!=invalid,"create metadata target");
    p.string(data,"abcdef");
    check(p("WriteFile",{h,data,6,count,0}),"write metadata target");
    constexpr std::array<std::pair<unsigned,unsigned>,7> fixed{{
        {0,40},{1,24},{8,16},{9,8},{16,28},{17,4},{18,24}
    }};
    for (auto [kind,bytes] : fixed) {
        m.write(result,UINT64_MAX);
        m.write(result+bytes,UINT64_MAX);
        check(!p(get,{h,kind,result,bytes-1}) && p.last==24 && m.read<Va>(result)==UINT64_MAX,
              "short fixed structure wrote a partial field");
        check(p(get,{h,kind,result,bytes}) && m.read<Va>(result+bytes)==UINT64_MAX,
              "information record overrun");
        m.write(0x13ffc,0xa5a5a5a5u);
        check(!p(get,{h,kind,0x14001-bytes,bytes}) && p.last==998 &&
              m.read<unsigned>(0x13ffc)==0xa5a5a5a5u,"faulting metadata output");
    }
    check(p(get,{h,18,result,24}) && m.read<Va>(result)==0x54524e53 && !m.read<Va>(result+16),
          "virtual volume and high part of file ID");
    const auto id=m.read<Va>(result+8);
    check(id && p("GetFileInformationByHandle",{h,result}) &&
          ((Va{m.read<unsigned>(result+44)}<<32)|m.read<unsigned>(result+48))==id,
          "file ID differs across Win32 APIs");
    check(!p(get,{h,2,result,8}) && p.last==234 && m.read<unsigned>(result)==14 &&
          m.read<char16_t>(result+4)==u'\\', "volume-relative name length after truncation");
    m.write(result+18,0xa5a5a5a5u);
    check(p(get,{h,2,result,18}) && m.read<unsigned>(result+18)==0xa5a5a5a5u,
          "counted name must not append NUL");
    check(!p(get,{h,13,result,512}) && p.last==50, "local files do not claim remote protocol");
    check(!p(get,{h,23,result,4}) && p.last==267, "directory-only information");
    check(!p(get,{h,99,result,512}) && p.last==87, "unknown information class");
    check(!p(set,{h,1,data,24}) && p.last==87, "write to read-only information class");
    check(!p(set,{h,6,data,7}) && p.last==24, "short EOF");
    check(!p(set,{h,0,0x13ff0,40}) && p.last==998, "unreadable basic information");
    m.write(data,UINT64_MAX);
    check(!p(set,{h,5,data,8}) && p.last==87 && !p(set,{h,6,data,8}) && p.last==87,
          "negative allocation or length");
    check(p(get,{h,1,result,24}) && m.read<Va>(result+8)==6, "failed setters changed file length");
    m.write(data,std::array<Va,5>{0,0,0,0,0x10});
    check(!p(set,{h,0,data,40}) && p.last==87,"setting directory attribute on a file");
    m.write(data,std::array<Va,5>{0,jan_2024,jan_2024+100,jan_2024+200,0x22});
    check(p(set,{h,0,data,40}),"set file metadata");
    check(p(get,{h,0,result,40}) && m.read<Va>(result+8)==jan_2024 &&
          m.read<Va>(result+16)==jan_2024+100 && m.read<Va>(result+24)==jan_2024+200 &&
          m.read<unsigned>(result+32)==0x22,"file metadata offsets or 100 ns precision");
    m.write(data,Va{3});
    check(p(set,{h,5,data,8}) && fs::file_size(prefix/"Case-雪")==3,
          "smaller allocation did not truncate");
    p.string(path2,u"C:\\New.txt");
    check(p("MoveFileW",{path,path2}),"rename by path");
    check(p(get,{h,24,result,32}) && m.read<unsigned>(result)==16 &&
          m.read<char16_t>(result+6)==u'N',"name stale after rename");
    check(!p(get,{h,7,result,37}) && p.last==234 && p(get,{h,7,result,38}) &&
          !m.read<unsigned>(result) && m.read<unsigned>(result+4)==14 && m.read<Va>(result+8)==3,
          "primary stream layout");
    check(p("CloseHandle",{h}),"metadata close");
    Process other(prefix);
    other.string(path,u"C:\\new.TXT");
    const auto second=other("CreateFileW",{path,0,7,0,3,0,0});
    check(second!=invalid && other(get,{second,18,result,24}) && other.memory.read<Va>(result+8)==id,
          "file ID changed across independent runtime");
    check(other("CloseHandle",{second}),"second metadata close");
    p.string(path,u"C:\\");
    const auto dir=p("CreateFileW",{path,1,7,0,3,0x02000000,0});
    check(dir!=invalid,"open root for metadata");
    check(p("DuplicateHandle",{invalid,dir,invalid,data,0,0,2}),"duplicate directory");
    const auto alias=m.read<Va>(data);
    check(p("DuplicateHandle",{invalid,dir,invalid,data,0,0,0}),"duplicate directory with no access");
    const auto limited=m.read<Va>(data);
    check(!p(get,{limited,20,result,128}) && p.last==5,"directory listing exceeded granted rights");
    check(p("CloseHandle",{limited}),"close limited directory");
    check(!p(get,{dir,20,0x13ffe,128}) && p.last==998,"directory metadata output fault");
    check(p(get,{dir,19,result,128}) && m.read<Va>(result+72)==id &&
          m.read<unsigned>(result+60)==14 && m.read<char16_t>(result+88)==u'N',
          "failed directory query advanced cursor or exposed metadata");
    check(!p(get,{alias,19,result,128}) && p.last==18,"duplicate reset directory cursor");
    check(p(get,{alias,20,result,128}) && m.read<Va>(result+72)==id,"restart via duplicate");
    check(!p(get,{dir,19,result,128}) && p.last==18,"unexpected extra directory entries");
    check(p("SetHandleInformation",{alias,2,2}) &&
          !p("DuplicateHandle",{invalid,alias,0,0,0,0,1}) && p.last==6,
          "close-source on protected directory");
    check(p("SetHandleInformation",{alias,2,0}) && p("DuplicateHandle",{invalid,alias,0,0,0,0,1}) &&
          !p("CloseHandle",{alias}) && p.last==6,"close-only duplication");
    check(p("CloseHandle",{dir}),"directory metadata close");
    check(!p("GetVolumePathNameW",{path,result,2}) && p.last==206,"short volume root");
    p.string(path,u"\\\\server\\share");
    check(!p("GetVolumePathNameW",{path,result,64}),"network path claimed as local");
}

void handle_lifetime(const fs::path& scratch) {
    const auto prefix=scratch/"lifetimes";
    Process p(prefix);
    auto& m=p.memory;
    constexpr auto get="GetFileInformationByHandleEx", set="SetFileInformationByHandle";
    constexpr Va remove_access=0x10000;
    p.string(path,u"source");
    const auto f=p("CreateFileW",{path,rw|remove_access,7,0,2,0,0});
    check(f!=invalid,"create lifetime source");
    m.write(data,std::array<Va,3>{});
    check(!p(set,{f,3,data,19}) && p.last==24, "short rename header");
    check(!p(set,{f,3,data,24}) && p.last==87, "empty rename");
    m.write(data+16,3u);
    check(!p(set,{f,3,data,24}) && p.last==87, "odd rename byte count");
    m.write(data+16,6u);
    check(!p(set,{f,3,data,24}) && p.last==87, "name exceeds rename buffer");
    check(!p(set,{f,3,data,26}) && p.last==123, "embedded NUL in counted name");
    m.write(0x13fec,std::array<unsigned,5>{0,0,0,0,4});
    check(!p(set,{f,3,0x13fec,24}) && p.last==998, "faulting name leaves source intact");
    auto rename = [&](std::u16string_view name, Va root, unsigned flags) {
        m.write(data,flags);
        m.write(data+8,root);
        m.write(data+16,unsigned(name.size()*2));
        m.write(data+20,name.data(),name.size()*2);
        return p(set,{f,22,data,20+name.size()*2});
    };
    check(!rename(u"outside",123,0) && p.last==6, "invalid root directory handle");
    check(!rename(u"outside",f,0) && p.last==267, "non-directory rename root");
    check(!rename(u"outside",0,0x80000000u) && p.last==50,"unknown rename flags");
    // There is nothing above the root directory of a drive.
    check(rename(u"../outside",0,0) && fs::exists(prefix/"outside") && !fs::exists(scratch/"outside"),"rename above the root");
    check(rename(u"source",0,0) && fs::exists(prefix/"source"),"rename back");
    check(!rename(u"C:\\.transmute\\registry-v1",0,1),"rename into prefix metadata");
    const auto sentinel=scratch/"outside";
    std::ofstream(sentinel)<<"untouched";
    fs::create_symlink(sentinel,prefix/"link");
    check(!rename(u"link",0,3) && p.last==5,"POSIX target symlink escape");
    check(fs::exists(prefix/"source") && fs::is_symlink(prefix/"link"),"failed rename had side effects");
    check(rename(u"SOURCE",0,0) && fs::exists(prefix/"SOURCE"),"case-only handle rename");
    m.write(data,1u);
    check(!p(set,{f,21,data,3}) && p.last==24 && !p(set,{f,4,data,0}) && p.last==24,
          "short disposition inputs");
    m.write(data,0x80000001u);
    check(!p(set,{f,21,data,4}) && p.last==87,"unknown disposition flags");
    p.files.set_attributes(u"SOURCE",1);
    m.write(data,1u);
    check(!p(set,{f,4,data,1}) && p.last==5,"deleted read-only file without override");
    m.write(data,17u);
    check(p(set,{f,21,data,4}) && p(get,{f,1,result,24}) && m.read<unsigned char>(result+20)==1,
          "ignore-readonly disposition");
    // Replace the marked path from outside the guest. The handle still
    // identifies its original object, now outside the permitted drive.
    fs::rename(prefix/"SOURCE",scratch/"relocated");
    std::ofstream(prefix/"SOURCE")<<"replacement";
    check(p("CloseHandle",{f}) && fs::exists(scratch/"relocated"),"removed moved-out file");
    std::string contents;
    check((std::ifstream(prefix/"SOURCE")>>contents) && contents=="replacement",
          "deletion followed replacement name");
    check((std::ifstream(sentinel)>>contents) && contents=="untouched","outside sentinel modified");

    p.string(path,u"held");
    const auto source=p("CreateFileW",{path,rw|remove_access,7,0,2,0,0});
    check(source!=invalid,"mapped deletion source");
    const auto section=p("CreateFileMappingW",{source,0,4,0,4096,0});
    check(section!=0,"section lifetime");
    m.write(data,1u);
    check(!p(set,{source,4,data,1}) && p.last==5,"mapped section deleted");
    check(p("CloseHandle",{section}),"close deletion section");
    unsigned access{};
    auto object=p.api.stream_file(source,access);
    const auto duplicate=p.api.duplicate_file(source,*object);
    object.reset();
    check(duplicate && p(set,{source,4,data,1}) && p("CloseHandle",{source}) &&
          fs::exists(prefix/"held"), "duplicate failed to pin pending deletion");
    check(p("CloseHandle",{duplicate}) && !fs::exists(prefix/"held"),"last duplicate close did not delete");
}

void regular_files(Process& p, const fs::path& prefix) {
    auto& m = p.memory;
    p.string(path, u"C:\\Данные.txt");
    p.string(path2, "c:/renamed.BIN");
    check(p("GetFileAttributesW", {path}) == UINT32_MAX && p.last == 2, "missing attrs");
    check(p("CreateFileW", {path, read_only, 1, 0, 3, 0, 0}) == invalid && p.last == 2, "OPEN_EXISTING");
    const auto h = p("CreateFileW", {path, rw, 0, 0, 2, 0x80, 0});
    check(h >= 0x10000 && h < 0x20000 && !p.last, "CreateFileW failed");
    check(p("CreateFileW", {path, rw, 0, 0, 2, 0, 0}) == invalid && p.last == 32, "shared truncation");
    check(p("GetFileType", {h}) == 1, "not a disk handle");
    const std::u16string final = uR"(\\?\C:\Данные.txt)";
    m.write(result, 0x1234u);
    check(p("GetFinalPathNameByHandleW", {h, 0, 0, 0}) == final.size()+1 &&
          p("GetFinalPathNameByHandleW", {h, result, final.size(), 0}) == final.size()+1 &&
          m.read<unsigned>(result) == 0x1234, "final path size and no short write");
    check(p("GetFinalPathNameByHandleW", {h, result, 128, 0}) == final.size() &&
          Call(m, {}).wide(result) == final, "full normalized DOS path");
    check(p("GetFinalPathNameByHandleA", {h, result, 128, 4}) == utf8(final.substr(6)).size() &&
          Call(m, {}).narrow(result) == utf8(final.substr(6)), "relative UTF-8 volume path");
    check(!p("GetFinalPathNameByHandleW", {h, result, 128, 3}) && p.last == 87,
          "conflicting final path volume flags");
    p.string(data, "first second");
    check(p("WriteFile", {h, data, 12, count, 0}) && m.read<unsigned>(count) == 12, "write");
    check(p("WriteFile", {h, 0x13fff, 2, count, 0}) == 0 && p.last == 1784 && !m.read<unsigned>(count),
          "bad source must fail before writing");
    check(p("GetFileSize", {h, count}) == 12 && !m.read<unsigned>(count), "file size/high part");
    check(p("GetFileSizeEx", {h, count}) && m.read<Va>(count) == 12, "file size ex");
    check(p("SetFilePointer", {h, static_cast<unsigned>(-6), 0, 2}) == 6, "seek signed");
    check(!p("ReadFile", {h, 0x13fff, 2, count, 0}) && p.last == 998, "bad destination");
    check(p("ReadFile", {h, result, 10, count, 0}) && m.read<unsigned>(count) == 6, "EOF short read");
    check(m.read<std::array<char,6>>(result) == std::array{'s','e','c','o','n','d'}, "offset data");
    check(p("ReadFile", {h, result, 10, count, 0}) && !m.read<unsigned>(count), "EOF read");
    m.write(overlap + 16, Va{1});
    check(p("ReadFile", {h, result, 5, count, overlap}) && m.read<Va>(overlap + 8) == 5,
          "OVERLAPPED read byte count");
    check(m.read<std::uint32_t>(result) == 0x74737269, "OVERLAPPED offset data");
    check(p("SetFilePointerEx", {h, 5, count, 0}) && m.read<Va>(count) == 5, "seek ex");
    check(p("SetEndOfFile", {h}) && p("FlushFileBuffers", {h}), "truncate and flush");
    m.write(count, jan_2024);
    check(p("SetFileTime", {h, count, 0, count}) && p("GetFileTime", {h, 0, 0, result}) &&
          m.read<Va>(result) == jan_2024, "set/get times");
    check(p("GetFileInformationByHandle", {h, result}) &&
          m.read<Va>(result+20) == jan_2024 && m.read<unsigned>(result+36) == 5 &&
          m.read<unsigned>(result+40) == 1 && m.read<unsigned>(result+48), "by-handle guest layout");
    check(p("CloseHandle", {h}) && !p("CloseHandle", {h}) && p.last == 6, "closed handle");
    std::string bytes;
    std::ifstream(prefix / "Данные.txt") >> bytes;
    check(bytes == "first", "independent host bytes");
    auto reopened = p("CreateFileW", {path, read_only, 1, 0, 4, 0, 0});
    check(reopened != invalid && p.last == 183, "OPEN_ALWAYS existing file last error");
    check(p("CloseHandle", {reopened}), "close reopened");
    p.string(path2, u"renamed.BIN");
    const auto pinned = p("CreateFileW", {path, read_only, 7, 0, 3, 0, 0});
    check(pinned != invalid && p("MoveFileW", {path, path2}), "move");
    check(p("GetFinalPathNameByHandleW", {pinned, result, 128, 2}) &&
          Call(m, {}).wide(result) == uR"(\Device\HarddiskVolume1\renamed.BIN)" &&
          p("GetFinalPathNameByHandleW", {pinned, result, 128, 8}) &&
          Call(m, {}).wide(result) == final && p("CloseHandle", {pinned}),
          "normalized and original opened names after rename");
    p.string(path2, "renamed.bin");
    check(p("GetFileAttributesExA", {path2, 0, result}) && m.read<unsigned>(result+32) == 5, "attribute data");
    p.string(path, u"*.bin");
    const auto find = p("FindFirstFileW", {path, result});
    check(find != invalid && m.read<unsigned>(result+32) == 5 &&
          Call(m, {}).wide(result+44) == u"renamed.BIN", "WIN32_FIND_DATAW layout");
    check(!p("FindNextFileW", {find, result}) && p.last == 18, "find exhaustion");
    check(p("FindClose", {find}), "find close");
    p.string(path, u"renamed.bin");
    const auto stream = p("FindFirstStreamW", {path, 0, result, 0});
    check(stream != invalid && m.read<Va>(result) == 5 && Call(m, {}).wide(result+8) == u"::$DATA", "stream");
    check(!p("FindNextStreamW", {stream, result}) && p.last == 38, "stream exhaustion");
    check(p("FindClose", {stream}), "stream close");
    check(!p("CreateHardLinkW", {path, path, 0}) && p.last == 50, "hard links explicitly unsupported");
}

void views(Process& p) {
    auto& m = p.memory;
    p.string(path, u"renamed.bin");
    p.string(path2, u"fixture-snapshot");
    const auto h = p("CreateFileW", {path, read_only, 1, 0, 3, 0, 0});
    check(h != invalid, "mapping file open");
    check(!p("OpenFileMappingW", {4, 0, path2}) && p.last == 2, "nonexistent map");
    const auto section = p("CreateFileMappingW", {h, 0, 2, 0, 0, path2});
    check(section && p("CloseHandle", {h}), "mapping creation");
    const auto duplicate = p("OpenFileMappingW", {4, 0, path2});
    check(duplicate && p("CloseHandle", {section}), "named mapping");
    check(!p("MapViewOfFile", {duplicate, 4, 0, 1, 0}) && p.last == 1132, "mapping alignment");
    const auto view = p("MapViewOfFile", {duplicate, 4, 0, 0, 0});
    check(view && !(view & 65535) && p("CloseHandle", {duplicate}), "mapped view lifetime");
    check(m.rights(view) == Read && Call(m, {}).narrow(view) == "first", "mapped content or rights");
    check(p("UnmapViewOfFile", {view}) && !m.mapped(view), "unmap");
    check(!p("UnmapViewOfFile", {view}) && p.last == 487, "double unmap");
    check(p("DeleteFileW", {path}), "delete after unmap");
}

void coherent_views(Process& p, const fs::path& prefix) {
    auto& m = p.memory;
    p.string(path, u"two-views.bin");
    p.string(path2, u"Local\\two-views");
    const auto file = p("CreateFileW", {path, rw, 7, 0, 2, 0x80, 0});
    check(file != invalid, "mapping file creation");
    p.string(data, "head");
    check(p("WriteFile", {file, data, 4, count, 0}), "mapping header write");
    const auto section = p("CreateFileMappingW", {file, 0, 4, 0, 0x12000, path2});
    check(section && p("GetFileSize", {file, 0}) == 0x12000, "writable mapping must extend backing file");
    const auto ro = p("OpenFileMappingW", {4, 0, path2});
    check(ro && !p("MapViewOfFile", {ro, 2, 0, 0, 0}) && p.last == 5, "limited mapping handle");
    const auto a = p("MapViewOfFile", {section, 2, 0, 0, 0});
    const auto b = p("MapViewOfFile", {ro, 4, 0, 65536, 0});
    const auto copy = p("MapViewOfFile", {section, 1, 0, 65536, 0});
    check(a && b && copy && a != b && m.rights(a) == (Read | Write) && m.rights(b) == Read &&
          m.read<unsigned>(a) == 0x64616568 && !m.read<Va>(b), "view offsets and rights");
    check(!p("MapViewOfFile", {section, 4, 0, 65536, 8193}) && p.last == 87, "view past section");
    check(!p("MapViewOfFileEx", {section, 4, 0, 0, 1, a}) && p.last == 487, "view address collision");
    check(!p("SetEndOfFile", {file}) && p.last == 1224 &&
          p("CreateFileW", {path, rw, 7, 0, 2, 0, 0}) == invalid && p.last == 1224,
          "another guest call truncated a mapped file");
    check(p("CloseHandle", {file}) && p("CloseHandle", {section}) && p("CloseHandle", {ro}),
          "section handle lifetime");
    m.write(a + 65536 + 4093, Va{0x3837363534333231ull});
    check(m.read<Va>(b+4093) == 0x3837363534333231ull, "overlapping views not coherent");
    m.write(copy + 4093, Va{0x1111111111111111ull});
    check(m.read<Va>(b+4093) == 0x3837363534333231ull, "copy-on-write modified shared bytes");
    try { m.write(b, 1u); throw std::runtime_error("wrote read-only mapping"); }
    catch (const MemoryFault& fault) { check(fault.access == Write, "write protection fault"); }
    check(!p("FlushViewOfFile", {b+8191, 2}) && p.last == 87 &&
          p("FlushViewOfFile", {a+65536+4093, 8}) && p("FlushViewOfFile", {copy, 0}), "flush range");
    std::ifstream disk(prefix / "two-views.bin", std::ios::binary);
    char bytes[8];
    check(disk.seekg(65536+4093).read(bytes,8) && std::string_view(bytes,8) == "12345678",
          "independent disk readback");
    check(p("UnmapViewOfFile", {a}) && !m.mapped(a) && m.read<Va>(b+4093) == 0x3837363534333231ull &&
          p("UnmapViewOfFile", {b}) && p("UnmapViewOfFile", {copy}), "view lifetimes");
    check(!p("OpenFileMappingW", {4, 0, path2}) && p.last == 2, "stale section");
    check(p("DeleteFileW", {path}), "delete after last section close");
}

void cow_subpages(Process& p) {
    auto& m = p.memory;
    const auto section = p("CreateFileMappingW", {invalid,0,4,0,65536,0});
    const auto a = p("MapViewOfFile", {section,2,0,0,0});
    const auto b = p("MapViewOfFile", {section,1,0,0,0});
    check(a && b && p("CloseHandle", {section}), "COW aliases");
    m.write(a + 4072, 0x11223344u);
    m.write(b + 4, 17u);
    m.write(a + 4072, 0x01020304u);
    m.write(a + 4096, 0x98765432u);
    check(m.read<unsigned>(b + 4072) == 0x11223344 && !m.read<unsigned>(a + 4) &&
          m.read<unsigned>(b + 4096) == 0x98765432, "COW detached an adjacent 4 KiB page");
    m.protect(b + 8192,4096,Read | Write | Guard);
    bool called{};
    try {
        m.atomic_update(b + 8190,8,[&](Va) { called = true; return Va{3}; });
        throw std::runtime_error("COW cross-page guard did not fault");
    } catch (const MemoryFault& fault) {
        check(fault.guard && fault.address == b + 8192 && !called, "COW guard touched transform");
    }
    m.write(a + 8190, Va{0x1122334455667788});
    check(m.read<Va>(b + 8190) == 0x1122334455667788, "faulting operation detached COW page");
    m.atomic_update(b + 8190,8,[](Va v) { return v + 3; });
    check(m.read<Va>(b + 8190) == 0x112233445566778b && m.read<Va>(a + 8190) == 0x1122334455667788,
          "COW atomic update leaked");
    check(p("UnmapViewOfFile",{a}) && p("UnmapViewOfFile",{b}), "COW cleanup");
}

void mapped_timing(Memory& memory, Va mapped) {
    constexpr Va private_address = 0x300000;
    memory.map(private_address, page_size, Read | Write);
    constexpr unsigned repeats = 3000;
    auto measure = [&](Va address, bool rmw) {
        memory.write(address,Va{7});
        const auto start = std::chrono::steady_clock::now();
        Va sum{};
        for (unsigned i = 0; i < repeats; ++i) {
            if (rmw) sum += memory.atomic_update(address,8,[](Va v) { return v+1; });
            else sum += memory.read<Va>(address);
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        check(sum == repeats * 7 + (rmw ? repeats * (repeats-1) / 2 : 0), "mapped timing checksum");
        return std::chrono::duration<double,std::nano>(elapsed).count() / repeats;
    };
    for (bool rmw : {false,true}) {
        std::array<double,7> local{}, shared{}, ratio{};
        for (unsigned sample = 0; sample < ratio.size(); ++sample) {
            if (sample % 2) shared[sample] = measure(mapped,rmw);
            local[sample] = measure(private_address,rmw);
            if (!(sample % 2)) shared[sample] = measure(mapped,rmw);
            ratio[sample] = shared[sample] / local[sample];
        }
        std::sort(local.begin(),local.end());
        std::sort(shared.begin(),shared.end());
        std::sort(ratio.begin(),ratio.end());
        std::printf("section_%s_ns private=%.1f shared=%.1f ratio=%.2f range=%.2f..%.2f\n",
                    rmw ? "atomic" : "read", local[3],shared[3],ratio[3],ratio.front(),ratio.back());
    }
    memory.unmap(private_address,page_size);
}

void crashed_writer(const fs::path& prefix) {
    Process p(prefix);
    p.string(path2, u"Local\\transaction");
    const auto section = p("OpenFileMappingW",{2,0,path2});
    const auto at = p("MapViewOfFile",{section,2,0,0,0});
    check(at && p("CloseHandle",{section}),"attach to named section");
    p.memory.atomic_update(at,8,[](Va old) -> Va {
        // Simulate process death while owning the shared transaction lock.
        // No stack unwinding or C++ destructors can help the surviving reader.
        std::_Exit(old == 88776655 ? 17 : 18);
    });
}

void mapped_transactions(Process& p, const fs::path& prefix, char* executable) {
    using Pair = Memory::Pair;
    for (bool disk : {false,true}) {
        Process q(prefix);
        for (auto* process : {&p,&q}) {
            process->string(path, u"atomic.bin");
            process->string(path2, u"Local\\transaction");
        }
        const auto f = disk ? p("CreateFileW",{path,rw,7,0,2,0,0}) : invalid;
        const auto first = p("CreateFileMappingW",{f,0,4,0,65536,disk ? 0 : path2});
        const auto g = disk ? q("CreateFileW",{path,rw,7,0,3,0,0}) : invalid;
        const auto second = disk ? q("CreateFileMappingW",{g,0,4,0,0,0}) : q("OpenFileMappingW",{2,0,path2});
        const auto a = p("MapViewOfFile",{first,2,0,0,0});
        const auto b = q("MapViewOfFile",{second,2,0,0,0});
        check(first && second && a && b, "transaction setup");
        if (disk) check(p("CloseHandle",{f}) && q("CloseHandle",{g}),"close mapping file handles");
        if (!disk) {
            p.memory.write(a,Va{88776655});
            pid_t pid{};
            auto root = prefix.string();
            char child[] = "--crashed-writer";
            char* args[]{executable,child,root.data(),nullptr};
            char* env[]{nullptr};
            int status{};
            check(!posix_spawn(&pid,executable,nullptr,nullptr,args,env) &&
                  waitpid(pid,&status,0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 17,
                  "abrupt writer did not reach transaction");
            check(q.memory.read<Va>(b) == 88776655 &&
                  p.memory.atomic_update(a,8,[](Va old) { return old+1; }) == 88776655 &&
                  q.memory.read<Va>(b) == 88776656, "stale writer blocked the surviving process");
            mapped_timing(p.memory,a+64);
        }

        // Separate VM instances have different C++ mutexes. Force contention
        // on a split 64-bit increment and on the two-word cmpxchg operation.
        constexpr unsigned n = 2048;
        p.memory.write(a+16384,Pair{0,~Va{0}});
        std::latch ready(2);
        auto worker = [&](Memory& memory, Va base) {
            ready.arrive_and_wait();
            for (unsigned i = 0; i < n; ++i) {
                memory.atomic_update(base+4093,8,[](Va value) { return value+1; });
                auto before = memory.read<Pair>(base+16384);
                for (;;) {
                    check(before[0] == ~before[1], "torn 128-bit read");
                    const Pair next{before[0]+1,~(before[0]+1)};
                    auto prior = memory.compare_exchange_pair(base+16384,16,before,next);
                    if (prior == before) break;
                    before = prior;
                }
            }
        };
        auto other = std::async(std::launch::async,worker,std::ref(q.memory),b);
        worker(p.memory,a);
        other.get();
        check(p.memory.read<Va>(a+4093) == 2*n && q.memory.read<Pair>(b+16384) == Pair{2*n,~Va{2*n}},
              "atomic mapped update lost or duplicated");
        q.memory.protect(b+4096,4096,Read);
        try {
            q.memory.compare_exchange_pair(b+4093,8,{2*n,0},{9,0});
            throw std::runtime_error("protected mapped exchange permitted");
        } catch (const MemoryFault& fault) {
            check(fault.address == b+4096 && fault.access == Write && p.memory.read<Va>(a+4093) == 2*n,
                  "faulting transaction committed partial bytes");
        }
        check(p("CloseHandle",{first}) && q("CloseHandle",{second}) &&
              p("UnmapViewOfFile",{a}) && q("UnmapViewOfFile",{b}), "transaction cleanup");
        if (disk) {
            std::ifstream input(prefix/"atomic.bin",std::ios::binary);
            Pair known{};
            input.seekg(16384).read(reinterpret_cast<char*>(known.data()),sizeof known);
            check(input && known == Pair{2*n,~Va{2*n}}, "native readback of shared disk counter");
            check(p("DeleteFileW",{path}), "delete counter backing");
        }
    }
}

void lock_child(const fs::path& prefix) {
    Process p(prefix);
    p.string(path, "locks.bin");
    const auto h = p("CreateFileA", {path,rw,7,0,3,0,0});
    check(h != invalid, "native child open");
    check(!p("ReadFile", {h,data,4,count,0}) && p.last == 33 && !p.memory.read<unsigned>(count) &&
          !p("WriteFile", {h,data,4,count,0}) && p.last == 33, "other process accessed exclusive bytes");
    p.memory.write(overlap+16, Va{3});
    check(!p("LockFileEx", {h,1,0,1,0,overlap}) && p.last == 33, "other process overlapping shared lock");
    check(!p("UnlockFile", {h,2,0,4,0}) && p.last == 158, "foreign range release");
    check(p("LockFile", {h,6,0,2,0}), "adjacent unrelated lock");
    // Process teardown, without an explicit unlock, releases the adjacent lock.
}

void byte_locks(Process& p, const fs::path& prefix, char* executable) {
    auto& m = p.memory;
    p.string(path, "locks.bin");
    const auto a = p("CreateFileA", {path,rw,7,0,2,0,0});
    const auto b = p("CreateFileA", {path,read_only,7,0,3,0,0});
    const auto metadata = p("CreateFileA", {path,0,7,0,3,0,0});
    check(a != invalid && b != invalid && metadata != invalid, "open handles for byte locking");
    check(!p("LockFile", {metadata,0,0,1,0}) && p.last == 5 && p("CloseHandle", {metadata}),
          "metadata-only handles cannot lock data");
    p.string(data, "abcdefgh");
    check(p("WriteFile", {a,data,8,count,0}) && p("LockFile", {b,2,0,4,0}), "read-only exclusive lock");
    const auto start = std::chrono::steady_clock::now();
    pid_t pid{};
    auto root = prefix.string();
    char child[] = "--lock-child";
    char* args[]{executable, child, root.data(), nullptr};
    char* env[]{nullptr};
    check(!posix_spawn(&pid, executable, nullptr, nullptr, args, env), "spawn native lock child");
    int status{};
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "native lock child failed");
    check(p("LockFile", {a,6,0,2,0}) && p("UnlockFile", {a,6,0,2,0}) &&
          !p("LockFile", {a,5,0,1,0}) && p.last == 33, "child exit released only its own locks");
    std::printf("lock_process_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());

    m.write(overlap, std::array<Va,4>{});
    check(!p("LockFileEx", {b,1,0,1,0,0x13fe1}) && p.last == 998 &&
          !p("LockFile", {b,0xfffffff0,0xffffffff,24,0}) && p.last == 307,
          "unsafe overlap / ranges past the last offset");
    check(p("LockFile", {b,0,0,0,0}) && p("UnlockFile", {b,0,0,0,0}) &&
          p("LockFile", {b,0xfffffff0,0x7fffffff,24,0}) && p("UnlockFile", {b,0xfffffff0,0x7fffffff,24,0}) &&
          p("LockFile", {b,100,0,0xffffffff,0xfffffff}) && p("UnlockFile", {b,100,0,0xffffffff,0xfffffff}),
          "locks of no bytes and beyond signed offsets");
    // Installing the shared [0,8) piece by piece must roll back [0,2)
    // when the same owner already has [2,6) and [6,8) is locked by a.
    check(p("LockFile", {a,6,0,2,0}) && !p("LockFileEx", {b,1,0,8,0,overlap}) && p.last == 33 &&
          p("LockFile", {a,0,0,2,0}) && p("UnlockFile", {a,0,0,2,0}) && p("UnlockFile", {a,6,0,2,0}),
          "failed compound lock leaked a subrange");
    check(p("LockFileEx", {b,1,0,8,0,overlap}) && p("LockFileEx", {b,1,0,8,0,overlap}) &&
          p("UnlockFile", {b,0,0,8,0}) && !p("WriteFile", {a,data,8,count,overlap}) && p.last == 33 &&
          p("UnlockFile", {b,0,0,8,0}) && p("WriteFile", {a,data,2,count,overlap}) &&
          !p("ReadFile", {a,data,8,count,overlap}) && p.last == 33 && p("UnlockFile", {b,2,0,4,0}),
          "duplicate shared locks and stronger exclusive remainder");
    constexpr Va big = 0x100000;
    m.map(big, 17 * page_size, Read | Write);
    check(p("LockFile", {b,65536,0,1,0}) && !p("WriteFile", {a,big,65537,count,overlap}) && p.last == 33 &&
          !m.read<unsigned>(count) && p("GetFileSize", {a,0}) == 8 && p("UnlockFile", {b,65536,0,1,0}),
          "large locked transfer committed an earlier chunk");
    m.unmap(big, 17 * page_size);

    const auto async = p("CreateFileA", {path,rw,7,0,3,0x40000000,0});
    check(async != invalid && p("LockFile", {b,0,0,4,0}) &&
          !p("LockFileEx", {async,2,0,4,0,overlap}) && p.last == 50 &&
          !p("LockFileEx", {async,3,0,4,0,overlap}) && p.last == 33 &&
          p("UnlockFile", {b,0,0,4,0}), "unsupported asynchronous waits or immediate conflict");
    const auto port = p("CreateIoCompletionPort", {async,0,313,1});
    check(port && p("LockFileEx", {async,3,0,4,0,overlap}) &&
          p("GetQueuedCompletionStatus", {port,count,result,result+8,0}) &&
          !m.read<unsigned>(count) && m.read<Va>(result) == 313 && m.read<Va>(result+8) == overlap &&
          p("CloseHandle", {async}) && p("CloseHandle", {port}), "immediate overlapped lock completion");
    const auto perf = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < 1000; ++i)
        check(p("LockFile", {a,0,0,8,0}) && p("UnlockFile", {a,0,0,8,0}), "lock cycle");
    std::printf("lock_unlock_1000_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - perf).count());
    for (unsigned action = 0; action < 3; ++action) {
        Process waiter(prefix);
        waiter.string(path, "locks.bin");
        const auto h = waiter("CreateFileA", {path,rw,7,0,3,0,0});
        check(h != invalid && p("LockFile", {b,0,0,4,0}), "wait precondition");
        std::promise<void> entered;
        auto future = std::async(std::launch::async, [&] {
            std::array<Va,6> args{h,2,0,4,0,overlap};
            Call call(waiter.memory,args);
            entered.set_value();
            auto result = waiter.api.dispatch("LockFileEx",call);
            return std::pair{result, call.error()};
        });
        entered.get_future().wait();
        check(future.wait_for(std::chrono::milliseconds(12)) == std::future_status::timeout, "did not block");
        if (action == 0) check(p("UnlockFile", {b,0,0,4,0}), "release waiting lock");
        if (action == 1) check(waiter("CloseHandle", {h}), "close waiting lock");
        if (action == 2) waiter.api.request_stop();
        check(future.wait_for(std::chrono::seconds(2)) == std::future_status::ready, "lock waiter hung");
        auto [outcome,error] = future.get();
        check(action == 0 ? outcome == 1 : (outcome == 0 && error == 995), "wrong lock wait status");
        if (action != 0) check(p("UnlockFile", {b,0,0,4,0}), "locked after cancellation");
    }
    check(p("CloseHandle", {a}) && p("CloseHandle", {b}) && p("DeleteFileA", {path}), "lock cleanup");
}

void hostile_locks(const fs::path& scratch) {
    const auto outside = scratch / "separate";
    fs::create_directory(outside);
    const auto sentinel = outside / "owned";
    std::ofstream(sentinel) << "original";
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        const auto root = scratch / ("lock-prefix-" + std::to_string(scenario));
        Process p(root);
        p.string(path,"target");
        const auto h = p("CreateFileA",{path,rw,7,0,2,0,0});
        check(h != invalid,"hostile prefix setup");
        const auto meta = root / ".transmute";
        if (!scenario) fs::create_directory_symlink(outside,meta);
        else {
            fs::create_directory(meta);
            const auto leaf = meta / ("byte-lock-" + std::to_string(p.files.info(u"target").index));
            if (scenario == 1) fs::create_symlink(sentinel,leaf);
            if (scenario == 2) fs::create_hard_link(sentinel,leaf);
            if (scenario == 3) std::ofstream(leaf) << "other";
        }
        check(!p("LockFile",{h,2,0,1,0}) && p.last == 5 && p("CloseHandle",{h}),"unsafe lock proxy accepted");
    }
    std::string contents;
    check((std::ifstream(sentinel) >> contents) && contents == "original" &&
          std::distance(fs::directory_iterator(outside),fs::directory_iterator{}) == 1, "lock escaped prefix");
}

void hostile_views(const fs::path& scratch) {
    {
        Process p(scratch / "section-domain");
        p.string(path2,u"Local\\missing\\nested");
        check(!p("CreateFileMappingW",{invalid,0,4,0,4096,path2}) && p.last == 3,
              "section in a directory that does not exist");
        // Local and Global are links in the object namespace, so they nest.
        p.string(path2,u"Local\\Global\\nested");
        const auto nested = p("CreateFileMappingW",{invalid,0,4,0,4096,path2});
        p.string(path2,u"Global\\nested");
        const auto direct = p("OpenFileMappingW",{4,0,path2});
        check(nested && direct && p("CloseHandle",{nested}) && p("CloseHandle",{direct}), "links in section names");
        p.string(path2,u"Global\\same");
        const auto global = p("CreateFileMappingW",{invalid,0,4,0,4096,path2});
        p.string(path2,u"Local\\same");
        const auto local = p("CreateFileMappingW",{invalid,0,4,0,4096,path2});
        check(global && local && !p.last, "Local and Global namespaces collided");
        p.string(path2,u"same");
        const auto alias = p("OpenFileMappingW",{4,0,path2});
        check(alias && p("CloseHandle",{local}) && p("CloseHandle",{global}), "default local namespace alias");
        Process other(scratch / "other-section-domain");
        other.string(path2,u"same");
        check(!other("OpenFileMappingW",{4,0,path2}) && other.last == 2 && p("CloseHandle",{alias}),
              "named section crossed prefix boundary");
    }
    const auto sentinel = scratch / "separate" / "owned";
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        const auto root = scratch / ("section-prefix-" + std::to_string(scenario));
        Process p(root);
        const auto meta = root / ".transmute";
        fs::create_directory(meta);
        const auto target = meta / (scenario % 2 ? "section-access" : "section-lock");
        if (scenario < 2) fs::create_symlink(sentinel,target);
        else if (scenario < 4) fs::create_hard_link(sentinel,target);
        else {
            std::ofstream(target) << "unexpected private file";
            fs::permissions(target,fs::perms::owner_read | fs::perms::owner_write);
        }
        check(!p("CreateFileMappingW",{invalid,0,4,0,4096,0}) && p.last == (scenario < 4 ? 5 : 13),
              "accepted forged section metadata");
    }
    std::string contents;
    check((std::ifstream(sentinel) >> contents) && contents == "original", "metadata wrote outside prefix");
}

void blocked_ports(Process& p) {
    auto& m = p.memory;
    for (bool shutdown : {false,true}) {
        const auto port = p("CreateIoCompletionPort", {invalid,0,0,1});
        check(port != 0, "standalone completion port");
        m.write(overlap, Va{1});
        std::optional<Va> outcome;
        unsigned last{};
        std::thread waiter([&] {
            std::array<Va,5> args{port,count,result,overlap,UINT32_MAX};
            Call call(m,args);
            outcome = p.api.dispatch("GetQueuedCompletionStatus",call);
            last = call.error();
        });
        // The API clears lpOverlapped after validating the port under its
        // lock. Observe that store to ensure the worker is already waiting.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (m.read<Va>(overlap) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        const bool waiting = m.read<Va>(overlap) == 0;
        if (shutdown) p.api.request_stop();
        else check(p("CloseHandle", {port}), "close waiting port");
        waiter.join();
        check(waiting && outcome == 0 && last == 735, "completion wait did not report abandonment");
        if (shutdown) check(p("CloseHandle", {port}), "close terminating port");
    }
}

void time_and_paths(Process& p) {
    auto& m = p.memory;
    m.write(data, jan_2024);
    check(p("FileTimeToSystemTime", {data, result}) &&
          m.read<std::uint16_t>(result) == 2024 && m.read<std::uint16_t>(result+2) == 1 &&
          m.read<std::uint16_t>(result+4) == 1 && m.read<std::uint16_t>(result+6) == 1 &&
          m.read<Va>(result+8) == 0, "SYSTEMTIME layout");
    check(p("SystemTimeToFileTime", {result, count}) && m.read<Va>(count) == jan_2024, "time reverse");
    check(p("GetTimeZoneInformation",{path})==0 && Call(m,{}).wide(path+4)==u"Coordinated Universal Time", "virtual time zone");
    check(p("SystemTimeToTzSpecificLocalTime",{0,result,overlap}) &&
          m.read<std::array<unsigned,4>>(overlap)==m.read<std::array<unsigned,4>>(result),"UTC local");
    m.write<std::int32_t>(path,60);
    check(p("SystemTimeToTzSpecificLocalTime",{path,result,overlap}) &&
          m.read<std::uint16_t>(overlap)==2023 && m.read<std::uint16_t>(overlap+8)==23,"zone year crossing");
    check(p("TzSpecificLocalTimeToSystemTime",{path,overlap,overlap}) &&
          m.read<std::array<unsigned,4>>(overlap)==m.read<std::array<unsigned,4>>(result),"reverse fixed zone");
    {
        // UTC-5 with daylight time from the second Sunday of March to the
        // first of November, both at 02:00 wall time.
        using Fields = std::array<std::uint16_t,8>;
        const auto zone = path, time = overlap;
        m.write(zone, std::array<std::byte,172>{});
        m.write<std::int32_t>(zone, 300);
        m.write(zone+68, Fields{0,11,0,1,2,0,0,0});
        m.write(zone+152, Fields{0,3,0,2,2,0,0,0});
        m.write<std::int32_t>(zone+168, -60);
        const auto hour = [&](const char* op, Fields fields) {
            m.write(time, fields);
            check(p(op, {zone, time, time}), "daylight conversion");
            return m.read<Fields>(time)[4];
        };
        check(hour("TzSpecificLocalTimeToSystemTime", {2024,3,0,10,1,59,59,0}) == 6 &&
              hour("TzSpecificLocalTimeToSystemTime", {2024,3,0,10,3,0,0,0}) == 7 &&
              hour("TzSpecificLocalTimeToSystemTime", {2024,11,0,3,1,59,0,0}) == 5 &&
              hour("TzSpecificLocalTimeToSystemTime", {2024,11,0,3,2,0,0,0}) == 7, "daylight local to UTC");
        check(hour("SystemTimeToTzSpecificLocalTime", {2024,3,0,10,6,59,59,0}) == 1 &&
              hour("SystemTimeToTzSpecificLocalTime", {2024,3,0,10,7,0,0,0}) == 3 &&
              hour("SystemTimeToTzSpecificLocalTime", {2024,11,0,3,5,59,0,0}) == 1 &&
              hour("SystemTimeToTzSpecificLocalTime", {2024,11,0,3,6,0,0,0}) == 1 &&
              hour("SystemTimeToTzSpecificLocalTime", {2025,1,0,1,3,0,0,0}) == 22, "daylight UTC to local");
        m.write(zone+68, Fields{});
        m.write(time, Fields{2024,3,0,10,1,0,0,0});
        check(!p("TzSpecificLocalTimeToSystemTime", {zone, time, time}) && p.last == 87, "incomplete daylight rule");
    }
    check(p("FileTimeToDosDateTime", {data, result, result+2}) && m.read<unsigned>(result) == 0x5821,
          "DOS date 2024-01-01");
    check(p("DosDateTimeToFileTime", {0x5821, 0, result}) && m.read<Va>(result) == jan_2024, "DOS reverse");
    check(!p("DosDateTimeToFileTime", {0, 0, result}) && p.last == 87, "invalid DOS date");
    check(p("GetCurrentDirectoryW", {0, 0}) == 4 && p("GetCurrentDirectoryW", {4, result}) == 3 &&
          Call(m, {}).wide(result) == u"C:\\", "cwd buffer lengths");
    p.string(path, u"child");
    check(p("CreateDirectoryW", {path, 0}) && p("SetCurrentDirectoryW", {path}), "enter subdirectory");
    p.string(path, u".\\file.txt");
    check(p("GetFullPathNameW", {path, 260, result, count}) == 17 &&
          Call(m, {}).wide(result) == u"C:\\child\\file.txt" && Call(m, {}).wide(m.read<Va>(count)) == u"file.txt",
          "full path or file part");
    check(p("GetLogicalDriveStringsW", {0, 0}) == 5 && p("GetLogicalDriveStringsW", {5, result}) == 4 &&
          m.read<std::uint16_t>(result+8) == 0, "logical drives MULTI_SZ");
    check(p("GetDiskFreeSpaceExW", {0, result, result+8, result+16}) &&
          m.read<Va>(result) <= m.read<Va>(result+8) && m.read<Va>(result+8) > 0, "disk totals");
    check(p("GetTempPathW", {260, result}) > 0 && Call(m, {}).wide(result).ends_with(u"\\"), "temp path");
    // TMP comes first, and an empty value counts as unset. The wide form
    // clears the unused part of the buffer, or all of one that is too short.
    std::u16string tmp = u"C:\\Windows", other = u"C:\\Other\\";
    p.api.bind_environment([&](std::u16string_view name) -> std::optional<std::u16string> {
        if (name == u"TMP") return tmp;
        if (name == u"TEMP") return other;
        return std::nullopt;
    });
    for (auto name : {"GetTempPathW", "GetTempPath2W"}) {
        for (unsigned i = 0; i < 24; ++i) m.write<char16_t>(result + 2*i, u'a');
        check(p(name, {20, result}) == 11 && Call(m, {}).wide(result) == u"C:\\Windows\\" &&
              m.read<char16_t>(result + 38) == 0 && m.read<char16_t>(result + 40) == u'a', "TMP and cleared tail");
        for (unsigned i = 0; i < 24; ++i) m.write<char16_t>(result + 2*i, u'a');
        check(p(name, {5, result}) == 12 && m.read<char16_t>(result) == 0 && m.read<char16_t>(result + 8) == 0 &&
              m.read<char16_t>(result + 10) == u'a' && p(name, {0, 0}) == 12, "short temp path buffer");
    }
    m.write<char>(result, 'a');
    check(p("GetTempPathA", {5, result}) == 12 && m.read<char>(result) == 'a', "short ANSI buffer untouched");
    tmp.clear();
    check(p("GetTempPathW", {260, result}) == 9 && Call(m, {}).wide(result) == other, "TEMP after an empty TMP");
    p.string(path, u"..");
    check(p("SetCurrentDirectoryW", {path}), "return to root");
    p.string(path, u"child");
    check(p("RemoveDirectoryW", {path}), "remove directory");
    p.string(path, u"..\\outside");
    check(p("CreateDirectoryW", {path, 0}), "above the root directory");
    p.string(path, u"C:\\outside");
    check(p("RemoveDirectoryW", {path}), "it is the root directory");
}

} // namespace

int main(int argc, char** argv) try {
    setenv("TRANSMUTE_TIME_ZONE","UTC",1);
    if (argc == 3 && std::string_view(argv[1]) == "--crashed-writer") {
        crashed_writer(argv[2]);
        return 2;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--lock-child") {
        lock_child(argv[2]);
        return 0;
    }
    Scratch scratch(argc > 1 ? fs::path(argv[1]) : fs::current_path());
    const auto root = scratch.path / "drive-c";
    Process p(root);
    Va args[]{17};
    Call other(p.memory, args);
    for (auto service : {"ReadFile", "WriteFile", "CloseHandle", "GetFileType"})
        check(!p.api.dispatch(service, other), "stole a non-file service");
    check(!FileApi::supports("CreateFileXYZ") && !p.api.dispatch("CreateFileXYZ", other), "unsupported name");
    const auto start = std::chrono::steady_clock::now();
    const auto metadata_start=std::chrono::steady_clock::now();
    handle_metadata(scratch.path/"metadata");
    handle_lifetime(scratch.path);
    std::printf("handle_metadata_us=%.1f\n",std::chrono::duration<double,std::micro>(
        std::chrono::steady_clock::now()-metadata_start).count());
    regular_files(p, root);
    views(p);
    coherent_views(p, root);
    time_and_paths(p);
    byte_locks(p, root, argv[0]);
    hostile_locks(scratch.path);
    cow_subpages(p);
    mapped_transactions(p,root,argv[0]);
    hostile_views(scratch.path);
    blocked_ports(p);
    std::printf("file_api_tests_us=%.1f\n", std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "file_api: %s\n", e.what());
    return 1;
}
