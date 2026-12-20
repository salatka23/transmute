#include "win64/runtime/managed_io.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

using namespace transmute::win64;
using Action = managed::FileAction;
namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

#define CHECK(ok) do { if (!(ok)) throw std::runtime_error("managed file check failed at " + std::to_string(__LINE__)); } while (0)

struct Scratch {
    fs::path root;
    Scratch() : root(fs::current_path()/("managed-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        CHECK(fs::create_directory(root));
        fs::create_directory(root/"prefix");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(root,ec); }
};

int main() {
    Scratch scratch;
    const auto root=scratch.root/"prefix";
    Files fsys(root);
    fsys.make_directory(u"C:\\temp");
    fsys.set_current_directory(u"C:\\temp");
    auto io=[&](managed::FileAction action,std::u16string_view name, const Bytes& data={}) {
        return managed_file(fsys,action,name,data);
    };
    constexpr auto name=u"κ中.txt";
    constexpr auto path=u"C:\\TEMP\\κ中.txt";
    CHECK(io(Action::Read,name).error==2);
    CHECK(io(Action::Read,u"missing\\sub").error==3);
    CHECK(io(Action::Exists,u"C:\\temp").error!=0);
    CHECK(io(Action::Write,u"C:\\temp",{1,2,3}).error==5);
    CHECK(io(Action::Write,std::u16string_view(u"x\0y",3),{1}).error!=0);
    CHECK(!fs::exists(root/"temp"/"x"));
    Bytes expected(65539);
    for (unsigned i=0;i<expected.size();++i) expected[i]=static_cast<std::uint8_t>(i*31+17);
    CHECK(!io(Action::Write,name,expected).error);
    CHECK(!io(Action::Exists,path).error);
    const auto disk=root/"temp"/"κ中.txt";
    std::ifstream input(disk,std::ios::binary);
    CHECK(input && Bytes(std::istreambuf_iterator<char>(input),{})==expected);
    input.close();
    CHECK(!io(Action::Append,path,{0,255,42}).error);
    expected.insert(expected.end(),{0,255,42});
    CHECK(io(Action::Read,name).data==expected);
    {
        // A Win32-style exclusive handle must prevent replacement, append,
        // reading and deletion, even though the managed code has no HANDLE.
        auto lock=fsys.open(name,0x80000000,0,3);
        CHECK(io(Action::Write,name,{0}).error==32);
        CHECK(io(Action::Append,name,{1}).error==32);
        CHECK(io(Action::Read,name).error==32);
        CHECK(io(Action::Delete,name).error==32);
    }
    CHECK(io(Action::Read,name).data==expected);
    CHECK(!io(Action::Write,name).error && fs::file_size(disk)==0);
    CHECK(!io(Action::Delete,name).error && !fs::exists(disk));
    CHECK(io(Action::Delete,name).error==2);
    CHECK(!io(Action::Append,name,{5,6}).error && io(Action::Read,path).data==Bytes({5,6}));
    // UTF-16LE's BOM followed by a NUL looks like a UTF-32LE BOM.
    // The encoder supplies the exact preamble length to avoid guessing.
    const Bytes text{2,0xff,0xfe,0,0,'A',0};
    CHECK(io(Action::AppendEncoded,u"absent",{}).error==87);
    CHECK(io(Action::AppendEncoded,u"absent",{4,0xff,0xfe}).error==87);
    CHECK(!fs::exists(root/"temp"/"absent"));
    CHECK(!io(Action::Write,name).error);
    CHECK(!io(Action::AppendEncoded,name,text).error);
    CHECK(!io(Action::AppendEncoded,name,text).error);
    CHECK(io(Action::Read,name).data==Bytes({0xff,0xfe,0,0,'A',0,0,0,'A',0}));
    // The stream and Win32 paths must share a single file table, even
    // after a seek or truncate. Check the stored bytes outside the adapter.
    {
        using Op = managed::StreamAction;
        CHECK(managed_open(fsys,std::u16string_view(u"x\0y",3),0x80000000,1,3).error==123);
        CHECK(managed_open(fsys,u"missing",0x80000000,1,3).error==2);
        auto stream=managed_open(fsys,path,0xc0000000,0,3);
        CHECK(!stream.error && stream.cursor);
        CHECK(managed_open(fsys,name,0x80000000,1,3).error==32);
        CHECK(io(Action::Read,name).error==32);
        auto& op=stream.cursor;
        CHECK(op(Op::Length,0,{}).result==10);
        CHECK(op(Op::SeekEnd,-4,{}).result==6);
        Bytes buf(6,0xa5);
        auto chunk=op(Op::Read,0,buf);
        CHECK(!chunk.error && chunk.result==4 && buf==Bytes({0,0,'A',0,0xa5,0xa5}));
        CHECK(op(Op::SeekCurrent,-11,{}).error==131);
        CHECK(op(Op::SeekCurrent,-9,{}).result==1);
        CHECK(op(Op::Write,0,buf).result==buf.size());
        CHECK(op(Op::SetLength,-1,{}).error==87);
        CHECK(!op(Op::SetLength,4,{}).error);
        CHECK(op(Op::SeekCurrent,0,{}).result==7);
        CHECK(!op(Op::Flush,0,{}).error);
        CHECK(op(Op::SeekBegin,3,{}).result==3);
        CHECK(op(Op::Read,0,buf).result==1 && buf[0]=='A');
        CHECK(!op(Op::Read,0,buf).result);
    }
    {
        auto only_read=managed_open(fsys,name,0x80000000,1,3);
        CHECK(!only_read.error);
        CHECK(only_read.cursor(managed::StreamAction::SetLength,0,{}).error==5);
        std::ifstream saved(disk,std::ios::binary);
        CHECK(saved && Bytes(std::istreambuf_iterator<char>(saved),{})==Bytes({0xff,0,0,'A'}));
    }
    // Do not allocate a huge object for a sparse input.
    fs::resize_file(disk,(64ull<<20)+1);
    const auto large=io(Action::Read,name);
    CHECK(large.error==223 && large.data.empty());
    const auto sentinel=scratch.root/"sentinel";
    std::ofstream(sentinel)<<"untouched";
    fs::create_symlink(sentinel,root/"temp"/"shortcut");
    CHECK(io(Action::Write,u"shortcut",{1,2,3}).error!=0);
    CHECK(managed_open(fsys,u"shortcut",0x40000000,1,2).error!=0);
    CHECK(fs::file_size(sentinel)==9);
    std::puts("managed file I/O shares guest paths, handles and size limits");
}
