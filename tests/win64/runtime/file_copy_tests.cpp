#include "win64/runtime/file_copy.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;
namespace fs=std::filesystem;
namespace {
using Clock=std::chrono::steady_clock;
constexpr unsigned fail_if_exists=1,restartable=2,open_for_write=4;
constexpr unsigned aborted=1235;
void check(bool value,const char* why) {
    if (!value) throw std::runtime_error(why);
}
struct Scratch {
    fs::path root;
    explicit Scratch(const fs::path& base):root(base/("copy-ex-"+std::to_string(Clock::now().time_since_epoch().count()))) {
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
    catch (const FileError& e) { check(e.code==status,"wrong file error"); return; }
    throw std::runtime_error("expected file error");
}

void existing(const fs::path& root,const std::string& data) {
    Files files(root);
    write(root/"target",std::string(data.size()+500,'x'));
    auto source=files.open(u"source",0x80000000,0,3);
    error(32,[&]{ files.copy(u"source",u"new",false); });
    check(!fs::exists(root/"new"),"sharing violation created output");
    source.reset();
    auto dest=files.open(u"target",0x80000000,1,3);
    error(32,[&]{ files.copy(u"source",u"TARGET",false); });
    check(fs::file_size(root/"target")==data.size()+500,"truncated shared target");
    dest.reset();
    error(32,[&]{ files.copy(u"source",u"SOURCE",false); });
    check(bytes(root/"source")==data,"self-copy modified source");
    files.set_attributes(u"source",2|0x20);
    files.copy(u"source",u"target",false);
    check(bytes(root/"target")==data && files.info(u"target").size==data.size(),"existing target not replaced");
    check(files.info(u"target").attributes==files.info(u"source").attributes &&
          files.info(u"target").write_time==files.info(u"source").write_time,"copy metadata");
    files.set_attributes(u"source",0x20);
    auto block=files.open(u"source",0x80000000,1,3);
    error(32,[&]{ files.copy(FileCopy{u"source",u"new",open_for_write}); });
    block.reset();
    auto cancelled=[](const auto&,const auto&,auto,auto,bool first) {
        return first ? FileCopy::proceed : FileCopy::cancel;
    };
    write(root/"replaced","old");
    error(aborted,[&]{ files.copy(FileCopy{u"source",u"replaced",0,cancelled}); });
    check(!fs::exists(root/"replaced"),"cancel retained an overwritten partial destination");
    write(root/"empty","");
    unsigned calls=0;
    files.copy(FileCopy{u"empty",u"zero",fail_if_exists,[&](const auto&,const auto&,auto n,auto done,bool first) {
        check(!n && !done && first,"invalid stream start for empty file"); ++calls;
        return FileCopy::proceed;
    }});
    check(calls==1 && bytes(root/"zero").empty(),"empty file copy");
}

void resume(const fs::path& root,const std::string& data) {
    auto interrupt=[&] {
        Files files(root);
        std::uint64_t partial{};
        FileCopy copy{u"source",u"resume",restartable|fail_if_exists};
        copy.progress=[&](const auto&,const auto&,auto total,auto done,bool first) {
            check(total==data.size() && done<total,"invalid total while stopping");
            if (first) return FileCopy::proceed;
            partial=done;
            return FileCopy::stop;
        };
        error(aborted,[&]{files.copy(copy);});
        check(partial && bytes(root/"resume")==data.substr(0,partial),"stopped copy prefix");
        return partial;
    };
    const auto offset=interrupt();
    {
        Files reopened(root);
        std::uint64_t start=0;
        FileCopy copy{u"source",u"resume",restartable|fail_if_exists};
        copy.progress=[&](const auto&,const auto&,auto,auto done,bool first) {
            if (first) start=done;
            return FileCopy::proceed;
        };
        reopened.copy(copy);
        check(start==offset && bytes(root/"resume")==data,"fresh runtime failed to resume");
        error(80,[&]{reopened.copy(copy);});
    }
    fs::remove(root/"resume");
    interrupt();
    std::fstream change(root/"resume",std::ios::in|std::ios::out|std::ios::binary);
    change.seekp(15); change.put(char(data[15]^0xff)); change.close();
    Files fresh(root);
    error(80,[&]{fresh.copy(FileCopy{u"source",u"resume",restartable|fail_if_exists});});
    check(bytes(root/"resume")[15]!=data[15],"restart trusted damaged content");
    bool recovered=false;
    fresh.copy(FileCopy{u"source",u"resume",restartable,[&](const auto&,const auto&,auto,auto done,bool first) {
        if (first) recovered=done==0;
        return FileCopy::proceed;
    }});
    check(recovered && bytes(root/"resume")==data,"modified checkpoint prefix was reused");
}

void cancellation(const fs::path& root) {
    Files files(root);
    std::atomic<bool> cancel{};
    std::promise<void> entered,proceed;
    unsigned callbacks=0;
    auto ready=entered.get_future(),resume=proceed.get_future();
    FileCopy copy{u"source",u"partial",0};
    copy.cancelled=[&]{return cancel.load();};
    copy.progress=[&](const auto&,const auto&,auto,auto,bool first) {
        ++callbacks;
        if (first) { entered.set_value(); resume.wait(); }
        return FileCopy::quiet;
    };
    std::thread interrupter([&]{
        ready.wait();
        cancel.store(true);
        proceed.set_value();
    });
    error(aborted,[&]{ files.copy(copy); });
    interrupter.join();
    check(callbacks==1 && !fs::exists(root/"partial"),"quiet mode lost cross-thread cancellation");
    copy.cancelled={};
    copy.progress=[&](const auto&,const auto&,auto,auto,bool first) {
        if (first) return FileCopy::proceed;
        fs::rename(root/"partial",root/"moved");
        write(root/"partial","unrelated");
        return FileCopy::cancel;
    };
    error(aborted,[&]{files.copy(copy);});
    check(bytes(root/"partial")=="unrelated","cleanup removed replacement name");
    fs::remove(root/"partial");
    struct Thrown {};
    copy.progress=[](const auto&,const auto&,auto,auto,bool first) {
        if (!first) throw Thrown{};
        return FileCopy::proceed;
    };
    bool caught=false;
    try { files.copy(copy); } catch (const Thrown&) { caught=true; }
    check(caught && !fs::exists(root/"partial"),"nonlocal callback cleanup");
    write(root.parent_path()/"external","outside");
    fs::create_symlink(root.parent_path()/"external",root/"symlink");
    error(5,[&]{files.copy(FileCopy{u"source",u"symlink",restartable});});
    error(5,[&]{files.copy(FileCopy{u"symlink",u"other",0x800});});
    check(bytes(root.parent_path()/"external")=="outside" && !fs::exists(root/"other"),"copy escaped prefix");
}
} // namespace

int main(int argc,char** argv) try {
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    const auto root=scratch.root/"prefix";
    fs::create_directory(root);
    std::string data(262567,'\0');
    for (std::size_t i=0;i<data.size();++i) data[i]=char((i*71+i/1024+15)&255);
    write(root/"source",data);
    const auto start=Clock::now();
    existing(root,data);
    resume(root,data);
    cancellation(root);
    std::printf("copy_bytes=%zu file_copy_tests_ms=%.2f\n",data.size(),
        std::chrono::duration<double,std::milli>(Clock::now()-start).count());
    return 0;
} catch(const std::exception& e) {
    std::fprintf(stderr,"copy: %s\n",e.what());
    return 1;
}
