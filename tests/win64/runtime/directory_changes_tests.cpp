#include "win64/abi/call.hpp"
#include "win64/runtime/directory_changes.hpp"
#include "win64/runtime/files.hpp"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;
using namespace std::chrono_literals;
namespace fs=std::filesystem;
namespace {
constexpr Va path=0x10000,buffer=0x11000,count=0x12000,ol=0x12100,second=ol+64,token=0x12345;
using Clock=std::chrono::steady_clock;

void check(bool value,const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<class F> void error(unsigned expected,F f) {
    try { f(); } catch (const FileError& e) { check(e.code==expected,"incorrect Win32 error"); return; }
    throw std::runtime_error("expected Win32 error");
}
struct Scratch {
    fs::path root;
    explicit Scratch(const fs::path& base):root(base/("directory-notify-"+std::to_string(Clock::now().time_since_epoch().count()))) {
        check(fs::create_directory(root),"create scratch");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(root,ec); }
};
struct Process {
    Memory memory;
    Files files;
    CompletionPorts ports;
    DirectoryChanges changes;
    std::shared_ptr<File> directory;
    explicit Process(const fs::path& root):files(root),changes(files,ports) {
        memory.map(path,4*page_size,Read|Write);
        directory=files.open(u"C:\\",1,7,3,0x02000000);
    }
    DirectoryChanges::Wait submit(unsigned filter,bool recursive,Va overlap=0,Va address=buffer,
                                  unsigned size=4096,Va callback=0) {
        std::array<Va,8> args{token,address,size,recursive,filter,count,overlap,callback};
        Call c(memory,args);
        return changes.read(directory,CompletionPorts::Binding{overlap!=0,0,0,{}},1,c);
    }
    void complete(DirectoryChanges::Wait wait) {
        auto result=std::async(std::launch::async,std::move(wait));
        if (result.wait_for(2s)!=std::future_status::ready) {
            changes.request_stop();
            throw std::runtime_error("notification timed out");
        }
        result.get();
    }
    void expect(unsigned action,std::u16string_view name,Va bytes=count) {
        const auto n=memory.read<unsigned>(bytes);
        check(n>=12+name.size()*2 && n<=15+name.size()*2,"wrong record size");
        check(!memory.read<unsigned>(buffer) && memory.read<unsigned>(buffer+4)==action &&
              memory.read<unsigned>(buffer+8)==name.size()*2,"wrong change record header");
        std::u16string text(name.size(),u' ');
        memory.read(buffer+12,text.data(),text.size()*2);
        check(text==name,"wrong UTF-16 record");
    }
};

int descriptors() {
    int count=0;
    for (int i=0;i<4096;++i) count+=fcntl(i,F_GETFD)!=-1;
    return count;
}
void child_write(const fs::path& executable,const fs::path& file) {
    auto program=executable.string(),path=file.string();
    char child[]="--child";
    char* args[]={program.data(),child,path.data(),nullptr};
    char* env[]={nullptr};
    pid_t pid{};
    check(!posix_spawn(&pid,program.c_str(),nullptr,nullptr,args,env),"launch independent writer");
    int status{};
    check(waitpid(pid,&status,0)==pid && WIFEXITED(status) && WEXITSTATUS(status)==0,"independent writer failed");
}

void cross_process(const fs::path& root,const fs::path& executable) {
    Process p(root);
    fs::create_directory(root/"nested");
    check(p.changes.statistics().snapshots==0,"eager watcher startup");
    const auto start=Clock::now();
    auto wait=p.submit(1,true);
    const auto initial=p.changes.statistics();
    check(wait && initial.active==1 && initial.pending==1 && initial.snapshots==1,"synchronous submission");
    const auto ready=Clock::now();
    std::this_thread::sleep_for(40ms);
    check(p.changes.statistics().snapshots==1,"directory observer polls while idle");
    const auto before=Clock::now();
    child_write(executable,root/"nested/file-世界");
    p.complete(std::move(wait));
    p.expect(1,u"nested\\file-世界");
    const auto finished=Clock::now();
    check(!p.changes.statistics().pending,"unreleased synchronous request");
    auto modified=p.submit(16,true);
    std::ofstream(root/"nested/file-世界",std::ios::app)<<"!";
    p.complete(std::move(modified));
    p.expect(3,u"nested\\file-世界");
    auto removed=p.submit(1,true);
    fs::remove(root/"nested/file-世界");
    p.complete(std::move(removed));
    p.expect(2,u"nested\\file-世界");
    std::printf("dir_observer register_us=%.1f idle_40ms_rescans=0 child_launch_write_notify_us=%.1f\n",
        std::chrono::duration<double,std::micro>(ready-start).count(),
        std::chrono::duration<double,std::micro>(finished-before).count());
}

void confinement(const fs::path& scratch) {
    const auto root=scratch/"pinned";
    Process p(root);
    auto wait=p.submit(1|2,true);
    fs::create_directory(root/".TrAnSmUtE");
    std::ofstream(root/".TrAnSmUtE/private")<<"private";
    fs::create_directory(scratch/"outside");
    std::ofstream(scratch/"outside/file")<<"guard";
    fs::create_directory_symlink(scratch/"outside",root/"junction");
    fs::create_symlink(scratch/"outside/file",root/"symlink");
    fs::create_hard_link(scratch/"outside/file",root/"hard");
    std::ofstream(scratch/"outside/more")<<"external";
    std::this_thread::sleep_for(20ms);
    check(p.changes.statistics().pending==1,"published an inaccessible directory entry");
    std::ofstream(root/"owned")<<"owned";
    p.complete(std::move(wait));
    p.expect(1,u"owned");
    p.changes.close(token);
    p.files.make_directory(u"C:\\moved");
    p.directory=p.files.open(u"moved",1,7,3,0x02000000);
    auto detached=p.submit(1,true);
    fs::rename(root/"moved",scratch/"detached");
    std::ofstream(scratch/"detached/foreign")<<"outside";
    error(5,[&]{p.complete(std::move(detached));});
    check(p.memory.read<unsigned>(count)==0,"detached names leaked");
}

void cancellation(const fs::path& root) {
    Process p(root);
    check(!p.submit(1,false,ol) && !p.submit(1,false,second),"asynchronous read blocked");
    error(87,[&]{p.submit(1,false,ol);});
    error(87,[&]{p.submit(2,false,ol+128);});
    error(1168,[&]{p.changes.cancel(token,ol+128,true);});
    std::thread other([&] { p.changes.cancel(token,0,false); });
    other.join();
    check(p.changes.statistics().pending==2,"CancelIo cancelled another issuer");
    auto waiter=p.changes.pending(token,second);
    p.changes.cancel(token,second,true);
    p.complete(std::move(waiter));
    check(p.memory.read<Va>(ol)==0x103 && p.memory.read<Va>(second)==0xc0000120,
          "targeted cancellation");
    std::ofstream(root/"saved")<<"x";
    if (auto wait=p.changes.pending(token,ol)) p.complete(std::move(wait));
    p.expect(1,u"saved",ol+8);
    check(!p.memory.read<Va>(ol),"remaining request cancelled");
    auto sync=p.submit(1,false);
    p.changes.close(token);
    error(995,[&]{p.complete(std::move(sync));});
    check(!p.changes.statistics().active && !p.changes.statistics().pending,"stale request on close");
    sync=p.submit(1,false);
    std::thread stop([&] { p.changes.request_stop(); });
    p.changes.request_stop();
    stop.join();
    error(995,[&]{p.complete(std::move(sync));});
    error(995,[&]{p.submit(1,false);});
}

void guest_memory(const fs::path& root) {
    Process p(root);
    for (auto mask:{0u,0x80u,0xffffffffu}) error(87,[&]{p.submit(mask,false,ol);});
    p.memory.write(ol,Va{123});
    error(998,[&]{p.submit(1,false,ol,buffer+2);});
    p.memory.protect(count,page_size,Read|Write|Guard);
    bool faulted=false;
    try { p.submit(1,false,0,count-8,20); }
    catch (const MemoryFault& fault) { faulted=fault.guard && fault.address==count; }
    check(faulted && p.memory.read<Va>(ol)==123 && !p.changes.statistics().active,"cross-page guard side effect");
    p.memory.write(ol+24,Va{100});
    error(6,[&]{p.submit(1,false,ol);});
    p.memory.write(ol+24,Va{0});
    error(8,[&]{p.submit(1,false,ol,buffer,4096,0x4000);});
    p.memory.write(buffer,Va{0x1234});
    p.submit(1,false,ol);
    auto wait=p.changes.pending(token,ol);
    p.memory.protect(buffer,page_size,Read);
    std::ofstream(root/"fault")<<"!";
    p.complete(std::move(wait));
    check(p.memory.read<Va>(ol)==0xc0000005 && !p.memory.read<Va>(ol+8) &&
          p.memory.read<Va>(buffer)==0x1234,"revoked buffer written by completion");
    p.memory.protect(buffer,page_size,Read|Write);
    p.submit(1,false,ol);
    wait=p.changes.pending(token,ol);
    p.memory.unmap(count,page_size);
    std::ofstream(root/"again")<<"!";
    p.complete(std::move(wait));
    check(!p.changes.statistics().pending,"unmapped OVERLAPPED stranded request");
}

void repeated(const fs::path& root) {
    Process p(root);
    const auto start=Clock::now();
    for (int i=0;i<80;i++) {
        p.submit(1,false,ol);
        std::ofstream(root/"rapid")<<"owned";
        p.changes.close(token);
        fs::remove(root/"rapid");
        p.submit(1,false,ol);
        check(p.memory.read<Va>(ol)==0x103,"stale notification recycled a handle");
        p.changes.close(token);
        check(!p.changes.statistics().active && !p.changes.statistics().pending,"registration leaked");
    }
    std::printf("dir_observer 160_open_close_races_ms=%.2f snapshots=%zu\n",
        std::chrono::duration<double,std::milli>(Clock::now()-start).count(),p.changes.statistics().snapshots);
}

void synchronous_dispatch(const fs::path& root) {
    Memory memory;
    Files files(root);
    FileApi api(files);
    memory.map(path,4*page_size,Read|Write);
    auto invoke=[&](std::string_view service,std::initializer_list<Va> args) {
        Call c(memory,std::span(args.begin(),args.size()));
        auto result=api.dispatch(service,c);
        return std::pair{result.value_or(UINT64_MAX),c.error()};
    };
    constexpr char16_t drive[]=u"C:\\", name[]=u"C:\\sync";
    memory.write(path,drive,sizeof(drive));
    const auto dir=invoke("CreateFileW",{path,1,7,0,3,0x02000000,0}).first;
    check(dir!=UINT64_MAX,"open synchronous directory");
    auto read=[&] { return invoke("ReadDirectoryChangesW",{dir,buffer,4096,0,1,count,0,0}); };
    auto sync=std::async(std::launch::async,read);
    const auto deadline=Clock::now()+2s;
    while (!api.wait_source(dir,{}).ready) {
        if (Clock::now()>=deadline) { api.request_stop(); throw std::runtime_error("sync read not registered"); }
        std::this_thread::yield();
    }
    memory.write(path,name,sizeof(name));
    const auto file=invoke("CreateFileW",{path,0x40000000,7,0,1,0,0}).first;
    if (sync.wait_for(2s)!=std::future_status::ready) { api.request_stop(); throw std::runtime_error("sync read blocked"); }
    check(sync.get().first==1 && file!=UINT64_MAX && memory.read<unsigned>(count)==20 &&
        memory.read<unsigned>(buffer+4)==1 && memory.read<unsigned>(buffer+8)==8,"sync completion on shared dispatch");
    check(invoke("ReadDirectoryChangesW",{file,buffer,4096,0,1,count,0,0}).second==5,"wrong access");
    check(invoke("CloseHandle",{file}).first==1,"close sync file");
    auto stopped=std::async(std::launch::async,read);
    api.request_stop();
    check(stopped.get().second==995,"shutdown left a synchronous read");
}
} // namespace

int main(int argc,char** argv) try {
    if (argc==3 && std::string_view(argv[1])=="--child") {
        std::ofstream file(argv[2],std::ios::binary);
        file<<"cross-process";
        file.close();
        return file.fail() ? 1 : 0;
    }
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    const auto start=Clock::now();
    cross_process(scratch.root/"cross",fs::absolute(argv[0]));
    const auto initial=descriptors();
    confinement(scratch.root);
    cancellation(scratch.root/"cancel");
    guest_memory(scratch.root/"guard");
    repeated(scratch.root/"reuse");
    synchronous_dispatch(scratch.root/"sync");
    check(descriptors()==initial,"directory observation leaked descriptors");
    std::printf("directory_changes_ms=%.2f descriptors_after=%d\n",
        std::chrono::duration<double,std::milli>(Clock::now()-start).count(),initial);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"directory_changes: %s\n",e.what());
    return 1;
}
