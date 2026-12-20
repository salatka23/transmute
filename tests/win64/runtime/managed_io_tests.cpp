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
    // Do not allocate a huge object for a sparse input.
    fs::resize_file(disk,(64ull<<20)+1);
    const auto large=io(Action::Read,name);
    CHECK(large.error==223 && large.data.empty());
    const auto sentinel=scratch.root/"sentinel";
    std::ofstream(sentinel)<<"untouched";
    fs::create_symlink(sentinel,root/"temp"/"shortcut");
    CHECK(io(Action::Write,u"shortcut",{1,2,3}).error!=0);
    CHECK(fs::file_size(sentinel)==9);
    std::puts("managed file I/O shares guest paths, handles and size limits");
}
