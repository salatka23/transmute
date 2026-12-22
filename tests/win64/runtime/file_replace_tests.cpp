#include "win64/runtime/files.hpp"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;
namespace fs=std::filesystem;
namespace {
using Clock=std::chrono::steady_clock;
void check(bool value,const char* why) {
    if (!value) throw std::runtime_error(why);
}
struct Scratch {
    fs::path root;
    explicit Scratch(const fs::path& base):root(base/("replace-"+std::to_string(Clock::now().time_since_epoch().count()))) {
        check(fs::create_directory(root),"create scratch");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(root,ec); }
};
std::string bytes(const fs::path& path) {
    std::ifstream input(path,std::ios::binary);
    check(bool(input),"missing output");
    return {std::istreambuf_iterator<char>(input),{}};
}
void write(const fs::path& path,const std::string& data) {
    std::ofstream output(path,std::ios::binary);
    output<<data;
    output.close();
    check(bool(output),"write fixture");
}
template<class F> void error(unsigned status,F fn) {
    try { fn(); }
    catch (const FileError& e) { check(e.code==status,"wrong replacement error"); return; }
    throw std::runtime_error("expected replacement error");
}

void failures(const fs::path& scratch) {
    const auto root=scratch/"prefix";
    Files files(root);
    fs::create_directory(root/"directory");
    write(root/"current","old");
    write(root/"next","updated");
    write(root/"backup","keep");
    write(scratch/"other","outside");
    fs::create_symlink(scratch/"other",root/"link");
    fs::create_hard_link(scratch/"other",root/"hard");
    files.open(u"current",0x100,7,3)->set_times(133485408000000000ULL,0,0);
    files.open(u"next",0x100,7,3)->set_times(133801632000000000ULL,0,0);
    const auto before=files.info(u"current"),input=files.info(u"next");
    error(5,[&]{files.replace(u"current",u"next",u"link",0);});
    error(5,[&]{files.replace(u"current",u"hard",u"backup",0);});
    error(5,[&]{files.replace(u"link",u"next",u"backup",0);});
    error(5,[&]{files.replace(u"current",u"next",u"directory",0);});
    error(5,[&]{files.replace(u"current",u"directory",u"backup",0);});
    if (files.absolute(u"..\\other")!=u"C:\\other") throw std::runtime_error("left the drive");
    error(5,[&]{files.replace(u"current",u"next",u".transmute\\registry",0);});
    error(87,[&]{files.replace(u"current",u"next",u"NEXT",0);});
    error(87,[&]{files.replace(u"current",u"CURRENT",u"backup",0);});
    error(50,[&]{files.replace(u"current",u"next",u"backup",1);});
    auto exclusive=files.open(u"backup",0x80000000,1,3);
    error(32,[&]{files.replace(u"current",u"next",u"backup",0);});
    exclusive.reset();
    // Force the second rename to fail after the swap. Only this disposable
    // subdirectory is restricted. Restore permissions before scratch cleanup.
    const auto denied=root/"directory";
    fs::permissions(denied,fs::perms::owner_read|fs::perms::owner_exec);
    const bool restricted=access(denied.c_str(),W_OK)<0;
    try {
        if (restricted) error(1176,[&]{files.replace(u"current",u"next",u"directory\\backup",0);});
    } catch (...) {
        fs::permissions(denied,fs::perms::owner_all);
        throw;
    }
    fs::permissions(denied,fs::perms::owner_all);
    const auto current=files.info(u"current"),next=files.info(u"next");
    check(current.index==before.index && current.creation_time==before.creation_time &&
          next.index==input.index && next.creation_time==input.creation_time,"rollback metadata mismatch");
    check(bytes(root/"current")=="old" && bytes(root/"next")=="updated" &&
          bytes(root/"backup")=="keep" && bytes(scratch/"other")=="outside" &&
          !fs::exists(denied/"backup"),"failed replace modified files");
    std::printf("replacement_rollback_exercised=%d\n",restricted);
}

void atomic_publication(const fs::path& root) {
    Files files(root);
    const std::string first(32768,'x'),second(32768,'y');
    write(root/"target",first);
    constexpr unsigned count=48;
    for (unsigned i=0;i<count;++i) write(root/("candidate-"+std::to_string(i)),i%2 ? first : second);
    std::atomic<bool> stop{},failed{};
    std::atomic<unsigned> reads{};
    auto reader=std::thread([&]{
        try {
            while (!stop.load()) {
                const auto data=bytes(root/"target");
                if (data!=first && data!=second) throw std::runtime_error("incomplete published file");
                ++reads;
            }
        } catch (...) { failed=true; }
    });
    while (!reads.load() && !failed.load()) std::this_thread::yield();
    auto start=Clock::now();
    try {
        for (unsigned i=0;i<count;++i) {
            const auto prior=files.info(u"target");
            files.replace(u"target",u"candidate-"+utf16(std::to_string(i)),u"backup",0);
            check(files.info(u"backup").index==prior.index,"backup identity differs");
        }
    } catch (...) { stop=true; reader.join(); throw; }
    stop=true;
    reader.join();
    check(!failed && reads && bytes(root/"target")==first && bytes(root/"backup")==second,
          "reader observed a partial or missing target");
    std::printf("replace_swaps=%u concurrent_lookups=%u ms=%.2f\n",count,reads.load(),
        std::chrono::duration<double,std::milli>(Clock::now()-start).count());
}
} // namespace

int main(int argc,char** argv) try {
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    failures(scratch.root);
    atomic_publication(scratch.root/"atomic");
    return 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"replace: %s\n",e.what());
    return 1;
}
