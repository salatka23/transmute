#include "win64/host/darwin/directory_changes.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace transmute::win64::darwin {
namespace {

void change(int queue, int fd, int filter, unsigned flags, unsigned notes, std::uint64_t id) {
    kevent64_s entry{};
    EV_SET64(&entry,fd,filter,flags,notes,0,id,0,0);
    while (kevent64(queue,&entry,1,nullptr,0,0,nullptr)<0)
        if (errno!=EINTR) throw FileError(31,"register directory observation");
}

constexpr unsigned descriptor_limit=4096, snapshot_limit=65536, depth_limit=256;
constexpr unsigned vnode_flags=NOTE_WRITE|NOTE_DELETE|NOTE_RENAME|NOTE_EXTEND|NOTE_ATTRIB|NOTE_REVOKE;

struct Subscription {
    unsigned& count;
    int fd;
    Subscription(unsigned& count, int fd) : count(count), fd(fd) { ++count; }
    ~Subscription() { close(fd); --count; }
    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;
};
} // namespace

DirectoryQueue::DirectoryQueue() : queue_(kqueue()) {
    if (queue_<0) throw FileError(4,"allocate directory event queue");
    try {
        if (fcntl(queue_,F_SETFD,FD_CLOEXEC)<0) throw FileError(31,"private directory event queue");
        change(queue_,1,EVFILT_USER,EV_ADD|EV_CLEAR,0,0);
    } catch (...) { close(queue_); throw; }
}

DirectoryQueue::~DirectoryQueue() { close(queue_); }

std::vector<std::uint64_t> DirectoryQueue::wait() {
    std::array<kevent64_s,64> events{};
    int count;
    do {
        count=kevent64(queue_,nullptr,0,events.data(),int(events.size()),0,nullptr);
    } while (count<0 && errno==EINTR);
    if (count<0) throw FileError(31,"wait for directory observation");
    std::vector<std::uint64_t> generations;
    generations.reserve(static_cast<std::size_t>(count));
    for (int i=0;i<count;++i) {
        const auto& event=events[i];
        if (event.flags & EV_ERROR) throw FileError(31,"directory observation event");
        if (event.filter==EVFILT_USER) return {};
        generations.push_back(event.udata);
    }
    if (generations.size()>1) {
        std::sort(generations.begin(),generations.end());
        generations.erase(std::unique(generations.begin(),generations.end()),generations.end());
    }
    return generations;
}

void DirectoryQueue::interrupt() noexcept {
    kevent64_s entry{};
    EV_SET64(&entry,1,EVFILT_USER,0,NOTE_TRIGGER,0,0,0,0);
    while (kevent64(queue_,&entry,1,nullptr,0,0,nullptr)<0 && errno==EINTR) {}
}

struct DirectoryObserver::Impl {
    DirectoryQueue& queue;
    Files& files;
    std::shared_ptr<File> directory;
    std::uint64_t generation;
    bool subtree, metadata;
    dev_t device{};
    std::unordered_map<std::uint64_t,Subscription> subscriptions;

    // Each directory owns a distinct descriptor even if other handles are
    // observing the same vnode. Closing one watch cannot remove another.
    int attach(int parent, const char* name, bool directory, std::uint64_t index) {
        if (const auto i=subscriptions.find(index); i!=subscriptions.end()) return i->second.fd;
        if (queue.descriptors_>=descriptor_limit) throw FileError(4,"directory observer limit");
        const int flags=O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|(directory? O_RDONLY|O_DIRECTORY : O_EVTONLY);
        const int fd=openat(parent,name,flags);
        if (fd<0) {
            if (errno==ENOENT) return -1;
            throw FileError(errno==EMFILE ? 4 : 5,"open directory observation target");
        }
        // Ownership transfers before any subsequent operation can throw.
        try { subscriptions.try_emplace(index,queue.descriptors_,fd); }
        catch (...) { close(fd); throw; }
        struct stat st{};
        if (fstat(fd,&st) || st.st_dev!=device || st.st_ino!=index ||
            (directory ? !S_ISDIR(st.st_mode) : (!S_ISREG(st.st_mode) || st.st_nlink!=1)))
            throw FileError(5,"directory observation target changed");
        change(queue.queue_,fd,EVFILT_VNODE,EV_ADD|EV_CLEAR,vnode_flags,generation);
        return fd;
    }
};

DirectoryObserver::DirectoryObserver(DirectoryQueue& queue, Files& files, std::shared_ptr<File> directory,
                                     std::uint64_t generation, bool subtree, bool metadata)
    : impl_(new Impl{queue,files,std::move(directory),generation,subtree,metadata,{},{}}) {
    const auto fd=impl_->directory->descriptor();
    struct stat root{};
    if (fstat(fd,&root) || !S_ISDIR(root.st_mode)) throw FileError(267,"directory handle required");
    impl_->device=root.st_dev;
    if (impl_->attach(fd,".",true,root.st_ino)<0) throw FileError(3,"directory no longer present");
}

DirectoryObserver::~DirectoryObserver() = default;

DirectoryObserver::Snapshot DirectoryObserver::snapshot() {
    auto& state=*impl_;
    const auto origin=state.files.final_name(*state.directory);
    Snapshot snapshot;
    const auto base=state.directory->descriptor();
    const auto root=state.directory->info().index;
    auto visit=[&](auto& self,int fd,std::uint64_t parent,const std::u16string& prefix,unsigned depth)->void {
        if (depth>depth_limit) throw FileError(206,"directory tree too deep");
        std::vector<FileInfo> entries;
        try { entries=state.files.enumerate_directory(fd,!depth && origin==u"C:\\",u"*",false); }
        catch (const FileError& e) { if (e.code==2) return; throw; }
        for (auto& info:entries) {
            if (info.name.find_first_of(u"\\:")!=info.name.npos) continue;
            const auto directory=(info.attributes & 16)!=0;
            const auto descend=state.subtree && directory;
            const auto index=info.index;
            int child=-1;
            std::string leaf_utf8;
            if (descend || state.metadata) {
                leaf_utf8=utf8(info.name);
                child=state.attach(fd,leaf_utf8.c_str(),directory,index);
                if (child<0) continue;
            }
            if (snapshot.size()>=snapshot_limit) throw FileError(1816,"directory notification entry limit");
            const auto leaf=info.name;
            info.name=prefix+leaf;
            if (info.name.size()>32767) throw FileError(206,"directory notification path too long");
            Entry entry{std::move(info),parent};
            if (state.metadata) {
                struct stat st{};
                if (fstat(child,&st)) throw FileError(5,"directory metadata unavailable");
                entry.mode=st.st_mode;
                entry.owner=st.st_uid;
                entry.group=st.st_gid;
            }
            const auto [i,added]=snapshot.try_emplace(index,std::move(entry));
            if (!added) throw FileError(5,"ambiguous directory identity");
            if (descend) {
                self(self,child,index,i->second.name+u"\\",depth+1);
                // Reject a subtree exchanged or moved outside the pinned tree
                // during traversal. No names from a failed scan are published.
                struct stat st{};
                if (fstatat(fd,leaf_utf8.c_str(),&st,AT_SYMLINK_NOFOLLOW) ||
                    st.st_dev!=state.device || st.st_ino!=index || !S_ISDIR(st.st_mode))
                    throw FileError(5,"directory changed during observation");
            }
        }
    };
    visit(visit,base,root,{},0);
    if (origin!=state.files.final_name(*state.directory)) throw FileError(5,"directory moved during observation");
    std::erase_if(state.subscriptions,[&](const auto& pair) {
        return pair.first!=root && !snapshot.contains(pair.first);
    });
    return snapshot;
}

} // namespace transmute::win64::darwin
