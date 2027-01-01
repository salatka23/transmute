#include "win64/runtime/com.hpp"
#include "win64/runtime/com_file.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/byte_locks.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <charconv>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Word = std::uint32_t;
using Guid = std::array<std::uint8_t,16>;
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid istream{12,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid sequential{0x30,0x3a,0x73,0x0c,0x1c,0x2a,0xce,0x11,0xad,0xe5,0,0xaa,0,0x44,0x77,0x3d};
constexpr Guid wic_stream{0x60,0xf8,0x5f,0x13,0xb7,0x22,0xdf,0x4d,0xb0,0xf6,0x21,0x8f,0x4f,0x29,0x9a,0x43};
constexpr Word invalid=0x80070057, bad_pointer=0x80004003, no_interface=0x80004002, no_memory=0x8007000e;
constexpr Word bad_function=0x80030001, bad_handle=0x80030006, bad_address=0x80030009;
constexpr Word write_fault=0x8003001d, medium_full=0x80030070, bad_flag=0x800300ff;
constexpr Word access_denied=0x80030005, lock_violation=0x80030021;
constexpr Word wrong_state=0x88982f04, not_initialized=0x88982f0c, not_implemented=0x80004001;
constexpr Word seek_error=0x80030019, owner_gone=no_memory; // the program freed the handle
constexpr std::string_view prefix="COM.Stream.";
constexpr Va chunk_size=65536, movable_zeroed=0x42;
struct StreamError { Word code; };

// Guest STATSTG on Win64. A memory stream has no name or timestamps.
struct Stat {
    Va name{};
    Word type{2}, padding{};
    Va size{}, modified{}, created{}, accessed{};
    Word mode{2}, locks{};
    Guid clsid{};
    Word state{}, reserved{};
};
static_assert(sizeof(Stat)==80 && offsetof(Stat,mode)==48);

// https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-createstreamonhglobal
// The guest handle, movable or fixed, including all GlobalLock and GlobalReAlloc
// bookkeeping, is shared by the stream and clones. No host storage aliases it.
struct Storage {
    VirtualMemory& vm;
    Memory& memory;
    mutable Va handle{};
    Va borrowed{},capacity{};
    bool owner{},shell{};
    std::shared_ptr<File> file;
    std::vector<Va> empty_locks; // the starts of locked regions without a byte
    Word mode{};
    bool plain{}; // a file stream of SHCreateStreamOnFile, not one of WIC
    // The stream of CreateStreamOnHGlobal, whose positions have 32 bits.
    bool global() const { return !file && !shell && !borrowed; }
    bool can_read() const { return !file || plain || (mode&3)!=1; }
    bool can_write() const { return !file || (mode&3)!=0; }
    Storage(VirtualMemory& vm, Memory& memory) : vm(vm), memory(memory) {}

    Va call(std::string_view name,Va value=0,Va flags=0) const {
        const std::array args{handle,value,flags};
        Call nested(memory,args);
        const auto result=vm.dispatch(name,nested).value();
        if (name=="GlobalSize" && nested.error()) throw StreamError{owner_gone};
        return result;
    }

    ~Storage() { if (owner && handle) call("GlobalFree"); }
    Va size() const {
        if (file) return file->size();
        return borrowed ? capacity : call("GlobalSize");
    }
    Word resize(Va bytes) const {
        if (file) {
            if (!can_write()) return access_denied;
            if (bytes>INT64_MAX) return bad_function;
            file->set_size(std::int64_t(bytes));
            return 0;
        }
        // This memory-stream implementation uses a 32-bit backing size.
        if (bytes>UINT32_MAX) return bad_function;
        if (bytes==size()) return 0;
        if (borrowed) return medium_full;
        // A fixed block may have to move, which gives it another handle.
        const auto moved=call("GlobalReAlloc",bytes,movable_zeroed);
        if (moved) handle=moved;
        return moved ? 0u : medium_full;
    }

    struct Access {
        const Storage& storage;
        const Va address;
        explicit Access(const Storage& storage)
            : storage(storage), address(storage.borrowed ? storage.borrowed : storage.call("GlobalLock")) {
            if (!address) throw StreamError{owner_gone};
        }
        ~Access() { if (!storage.borrowed) storage.call("GlobalUnlock"); }
    };
};

void check_source(Memory& memory,Va address,Va count) {
    if (address>UINT64_MAX-count) throw StreamError{bad_address};
    for (Va at=address;at<address+count;) {
        memory.read<std::uint8_t>(at);
        at+=std::min(page_size-at%page_size,address+count-at);
    }
}

// Small stream reads (headers, integers) need no allocation. Both reads
// and writes overwrite each byte of a transfer before exposing it.
struct TransferBuffer {
    std::array<std::uint8_t,512> local;
    std::unique_ptr<std::uint8_t[]> large;

    explicit TransferBuffer(Va count) {
        if (count>local.size()) large=std::make_unique_for_overwrite<std::uint8_t[]>(std::min(count,chunk_size));
    }
    std::uint8_t* data() { return large ? large.get() : local.data(); }
};

// At most one bounded transfer buffer per operation. Check all guest
// destination pages before publishing any part of a cross-page read.
void copy_bytes(Memory& memory,Va to,Va from,Va count) {
    if (!count) return;
    memory.check_write(to,count);
    TransferBuffer buffer(count);
    for (Va offset=0;offset<count;) {
        const auto n=std::min(count-offset,chunk_size);
        const auto start=to>from && to-from<count ? count-offset-n : offset;
        memory.read(from+start,buffer.data(),n);
        memory.write(to+start,buffer.data(),n);
        offset+=n;
    }
}

struct Stream {
    std::shared_ptr<Storage> storage;
    Va self{}, position{};
    Word references{1};
    bool imaging{},initializing{};
    Va delegate{},base{},limit{UINT64_MAX};
    Va parent{};
    explicit Stream(std::shared_ptr<Storage> backing) : storage(std::move(backing)) {}
    ~Stream() { if (self) storage->vm.release(self); }
    bool ready() const { return delegate || storage->handle || storage->borrowed || storage->file; }
    Va size() const {
        const auto length=storage->size();
        return base<length ? std::min(length-base,limit) : 0;
    }
    Word resize(Va bytes) const {
        if (!imaging && storage->global()) bytes=Word(bytes);
        if (parent) return bytes==size() ? 0u : medium_full;
        return storage->resize(bytes);
    }
    Va available() const {
        const auto length=size();
        return position<length ? length-position : 0;
    }
    Va read(Va destination,Va requested) {
        if (!storage->can_read()) throw StreamError{access_denied};
        const auto count=std::min(requested,available());
        if (count && storage->file) {
            auto& m=storage->memory;
            m.check_write(destination,count);
            TransferBuffer bytes(count);
            Va done{};
            while (done<count) {
                const auto n=storage->file->read_at(bytes.data(),std::min(count-done,chunk_size),base+position);
                if (!n) break;
                m.write(destination+done,bytes.data(),n);
                position+=n;
                done+=n;
            }
            return done;
        }
        if (count) {
            Storage::Access access(*storage);
            const auto source=access.address+base+position;
            if (storage->borrowed) check_source(storage->memory,source,count);
            copy_bytes(storage->memory,destination,source,count);
            position+=count;
        }
        return count;
    }
    Word write(Va source,Word count) {
        if (!storage->can_write()) return access_denied;
        if (!count) return 0;
        const auto maximum=storage->file ? Va(INT64_MAX) : Va(UINT32_MAX);
        if (position>maximum-count || base>maximum-count-position) return medium_full;
        auto& memory=storage->memory;
        // Preflight one byte on every source page before resizing. A
        // failing write must not leave the stream extended or advanced.
        check_source(memory,source,count);
        if (storage->file) {
            if (parent && position+count>size()) return medium_full;
            TransferBuffer bytes(count);
            for (Va done=0;done<count;) {
                const auto request=std::min(count-done,chunk_size);
                memory.read(source+done,bytes.data(),request);
                const auto n=storage->file->write_at(bytes.data(),request,base+position);
                if (!n) return write_fault;
                position+=n;
                done+=n;
            }
            return 0;
        }
        if (position+count>size()) {
            if (const auto hr=resize(position+count)) return hr;
        }
        Storage::Access access(*storage);
        copy_bytes(memory,access.address+base+position,source,count);
        position+=count;
        return 0;
    }
    Word seek(Va distance,Word origin,Va out) {
        if (!imaging && storage->global()) {
            // Only the low half of the distance counts, with its sign.
            const auto anchor=origin==1 ? position : origin==2 ? size() : 0;
            const auto next=std::int64_t(anchor)+std::int32_t(Word(distance));
            const bool good=origin<=2 && next>=0 && next<=std::int64_t(UINT32_MAX);
            if (out) storage->memory.write(out,good ? Va(next) : position);
            if (good) position=Va(next);
            return good ? 0u : seek_error;
        }
        if (origin>2) return bad_function;
        // SEEK_SET interprets the 64-bit displacement as unsigned.
        Va next=distance;
        if (origin) {
            const auto anchor=origin==1 ? position : size();
            next+=anchor;
            if (distance>>63 ? next>anchor : next<anchor) return bad_function;
        }
        if (storage->file && next>INT64_MAX) return bad_function;
        if (out) storage->memory.write(out,next);
        position=next;
        return 0;
    }
};

struct Scratch {
    VirtualMemory& vm;
    Va address;
    ~Scratch() { if (address) vm.release(address); }
};

Word stream_error(Word error) {
    switch (error) {
    case 2: case 3: case 5: case 6: case 8: case 19: case 29: case 30: case 32: case 33: case 80: case 112:
        return 0x80030000u|error;
    case 183: return 0x80030050u;
    default: return 0x80070000u|(error&0xffff);
    }
}

// https://learn.microsoft.com/windows/win32/api/shlwapi/nf-shlwapi-istream_read
// Resolve the guest vtable on every call. These helpers must also accept
// application-owned IStreams which can reenter any of our services.
Word stream_helper(VirtualMemory& vm,std::string_view name,Call& c) {
    auto& m=c.memory;
    const auto self=c.arg(0);
    if (!self) return invalid;
    const auto table=m.read<Va>(self);
    if (!table || table>UINT64_MAX-8*13) return bad_pointer;
    auto method=[&](unsigned slot,auto... args) {
        const auto target=m.read<Va>(table+8*slot);
        if (!target) return bad_pointer;
        const std::array<Va,1+sizeof...(args)> values{self,Va(args)...};
        return Word(c.callback(target,values));
    };
    if (name=="IStream_Reset") return method(5,0,0,0);
    Scratch scratch{vm,vm.allocate(sizeof(Stat),true)};
    if (!scratch.address) return no_memory;
    if (name=="IStream_Size") {
        if (!c.arg(1)) return invalid;
        const auto status=method(12,scratch.address,1);
        if (status&0x80000000u) return status;
        m.write(c.arg(1),m.read<Va>(scratch.address+16));
        return 0;
    }
    const auto count=Word(c.arg(2));
    if (name=="IStream_Copy") {
        if (!c.arg(1)) return invalid;
        const auto hr=method(7,c.arg(1),count,scratch.address,scratch.address+8);
        if (hr&0x80000000u) return hr;
        return m.read<Va>(scratch.address)==count && m.read<Va>(scratch.address+8)==count ? 0u : 0x80004005;
    }
    const auto status=method(name=="IStream_Read" ? 3 : 4,c.arg(1),count,scratch.address);
    if (status&0x80000000u) return status;
    return m.read<Word>(scratch.address)==count ? 0u : 0x80004005;
}
} // namespace

bool Com::shlwapi_supports(std::string_view name) {
    constexpr std::string_view api[]{
        "SHCreateMemStream","SHCreateStreamOnFileA","SHCreateStreamOnFileW","SHCreateStreamOnFileEx",
        "IStream_Read","IStream_Write","IStream_Reset","IStream_Size","IStream_Copy"
    };
    return std::ranges::find(api,name)!=std::end(api);
}

struct Com::NativeStreams {
    Com& owner;
    VirtualMemory& vm;
    std::mutex mutex;
    std::array<Va,18> slots{};
    std::map<Va,std::shared_ptr<Stream>> objects;

    explicit NativeStreams(Com& com) : owner(com),vm(com.vm_) {}

    Word open_file(Storage& storage,std::u16string_view path,Word mode,Word attributes,bool create_new) {
        constexpr Word create=0x1000;
        const auto access=mode&3u;
        if ((mode&~(create|0x73u)) || access==3) return bad_flag;
        // A stream for writing can read its file too.
        const auto desired=(access==1 && !storage.plain ? 0u : 0x80000000u)|(access ? 0x40000000u : 0u);
        Word share{};
        switch (mode&0x70) {
        case 0x10: share=0; break; // STGM_SHARE_EXCLUSIVE
        case 0x20: share=1; break; // STGM_SHARE_DENY_WRITE
        case 0x30: share=2; break; // STGM_SHARE_DENY_READ
        case 0: case 0x40: share=3; break;
        default: return bad_flag;
        }
        const auto disposition=(mode&create) ? 2u : create_new ? 1u : 3u;
        // SHCreateStreamOnFileEx translates CreateFile errors with
        // HRESULT_FROM_WIN32. Once open, IStream operations use STG_E_*.
        // https://learn.microsoft.com/windows/win32/appxpkg/how-to-extract-content-from-a-package
        try { storage.file=owner.files_->open(path,desired,share,disposition,attributes); }
        catch (const FileError& e) { return 0x80070000u|(e.code&0xffff); }
        storage.mode=mode&0x73;
        storage.shell=true;
        return 0;
    }

    // https://learn.microsoft.com/windows/win32/api/shlwapi/nf-shlwapi-shcreatememstream
    Va memory_stream(Call& c) {
        const auto source=c.arg(0);
        const auto count=source ? Word(c.arg(1)) : 0u;
        if (count) check_source(c.memory,source,count);
        auto storage=std::make_shared<Storage>(vm,c.memory);
        const std::array<Va,2> args{movable_zeroed,count};
        Call alloc(c.memory,args);
        storage->handle=vm.dispatch("GlobalAlloc",alloc).value();
        if (!storage->handle) return 0;
        storage->owner=true;
        storage->shell=true;
        if (count) {
            Storage::Access access(*storage);
            copy_bytes(c.memory,access.address,source,count);
        }
        Scratch out{vm,vm.allocate(sizeof(Va))};
        if (!out.address || publish(storage,0,out.address)) return 0;
        return c.memory.read<Va>(out.address);
    }

    // https://learn.microsoft.com/windows/win32/api/shlwapi/nf-shlwapi-shcreatestreamonfileex
    Word open(Call& c,std::string_view name) {
        const bool extended=name=="SHCreateStreamOnFileEx";
        const auto output=c.arg(extended ? 5 : 2);
        if (!output) return bad_pointer;
        auto& m=c.memory;
        m.write<Va>(output,0);
        if (!c.arg(0) && name.ends_with('A')) return 0x80070003; // ERROR_PATH_NOT_FOUND
        if (!owner.files_ || !c.arg(0) || (extended && c.arg(4))) return invalid;
        auto mode=Word(c.arg(1));
        // STGM_TRANSACTED, STGM_CONVERT and STGM_DELETEONRELEASE. The simple
        // form refuses them. The extended one takes the last two but gives
        // them no effect: the file stays after the release. We do not
        // implement transactions, so that a commit is never pretended.
        constexpr Word transacted=0x10000, convert=0x20000, delete_on_release=0x04000000;
        if (mode&(extended ? transacted : transacted|convert|delete_on_release)) return invalid;
        mode&=~(convert|delete_on_release);
        const auto attributes=extended ? Word(c.arg(2)) : 0u;
        const auto path=stream_files::name(c,c.arg(0),name.ends_with('A'));
        if (path.empty()) return invalid;
        auto storage=std::make_shared<Storage>(vm,m);
        const bool create_new=extended && Word(c.arg(3));
        storage->plain=true;
        if (const auto status=open_file(*storage,path,mode,attributes,create_new)) return status;
        return publish(storage,0,output);
    }

    Word publish(const std::shared_ptr<Storage>& storage,Va position,Va out,bool imaging=false,const Stream* clone=nullptr) {
        auto object=std::make_shared<Stream>(storage);
        object->position=position;
        object->imaging=imaging;
        const auto bytes=(imaging ? 18 : 14)*sizeof(Va);
        object->self=vm.allocate(sizeof(Va)+bytes);
        const auto address=object->self;
        if (!address) return no_memory;
        auto& memory=storage->memory;
        memory.write(address,address+8);
        memory.write(address+8,slots.data(),bytes);
        if (!objects.emplace(address,object).second) return no_memory;
        try { memory.write(out,address); }
        catch (...) { objects.erase(address); throw; }
        if (clone && clone->parent) {
            object->base=clone->base;
            object->limit=clone->limit;
            object->parent=clone->parent;
            ++objects.at(object->parent)->references;
        }
        return 0;
    }

    Word create(Call& c) {
        const auto handle=c.arg(0), out=c.arg(2);
        if (!out) return invalid;
        c.memory.write<Va>(out,0);
        auto storage=std::make_shared<Storage>(vm,c.memory);
        storage->handle=handle;
        if (!handle) {
            const std::array<Va,2> args{movable_zeroed,0};
            Call allocate(c.memory,args);
            storage->handle=vm.dispatch("GlobalAlloc",allocate).value();
            if (!storage->handle) return no_memory;
            storage->owner=true; // undo the allocation on construction failure
        } else if (storage->size()>UINT32_MAX) return invalid;
        const auto result=publish(storage,0,out);
        if (!result) storage->owner=Word(c.arg(1))!=0;
        return result;
    }

    // https://learn.microsoft.com/windows/win32/api/wincodec/nf-wincodec-iwicstream-initializefrommemory
    // A caller-owned buffer is a live alias, never a GlobalAlloc handle. The
    // guest can revoke it at any time, so revalidate individual transfers.
    Word initialize(Call& c,std::unique_lock<std::mutex>& lock,const std::shared_ptr<Stream>& stream,unsigned slot) {
        if (stream->ready() || stream->initializing) return wrong_state;
        const auto source=c.arg(1);
        if (!source) return invalid;
        if (slot==15) {
            // https://learn.microsoft.com/windows/win32/api/wincodec/nf-wincodec-iwicstream-initializefromfilename
            // Failed opens leave the stream uninitialized. Only the write-
            // only mode creates or truncates a file.
            const auto access=Word(c.arg(2));
            if (!owner.files_ || !stream_files::valid_access(access)) return invalid;
            const auto mode=access==stream_files::read ? 0x20u : access==stream_files::write ? 0x1011u : 0x12u;
            return open_file(*stream->storage,stream_files::name(c,source),mode,0,false);
        }
        if (slot==16) {
            const auto capacity=Word(c.arg(2));
            if (!capacity || source>UINT64_MAX-capacity) return invalid;
            check_source(c.memory,source,capacity);
            stream->storage->borrowed=source;
            stream->storage->capacity=capacity;
            return 0;
        }
        const auto it=objects.find(source);
        if (it!=objects.end() && !it->second->ready()) return invalid;
        if (slot==17) {
            // Region cursors are independent of their parent's seek position.
            // Pin the original stream and resolve the backing on every access
            // because even a live HGLOBAL can move between calls.
            if (it==objects.end() || it->second->delegate) return not_implemented;
            const auto offset=c.arg(2),length=c.arg(3);
            const auto& parent=*it->second;
            const auto available=parent.size();
            if (offset>available || length>available-offset) return invalid;
            stream->storage=parent.storage;
            stream->base=parent.base+offset;
            stream->limit=length;
            stream->parent=source;
            ++it->second->references;
            return 0;
        }
        // InitializeFromIStream forwards methods to an arbitrary guest
        // implementation. The guest may drop the wrapper inside AddRef.
        const auto table=c.memory.read<Va>(source);
        const auto add=c.memory.read<Va>(table+8),drop=c.memory.read<Va>(table+16);
        if (!add || !drop) return invalid;
        stream->initializing=true;
        const std::array args{source};
        lock.unlock();
        try { c.callback(add,args); }
        catch (...) {
            lock.lock();
            stream->initializing=false;
            throw;
        }
        lock.lock();
        stream->initializing=false;
        if (!stream->references) {
            lock.unlock();
            c.callback(drop,args);
            return wrong_state;
        }
        stream->delegate=source;
        return 0;
    }

    Word forward(Call& c,std::unique_lock<std::mutex>& lock,Va target,unsigned slot) {
        constexpr unsigned counts[]{0,0,1,4,4,4,2,5,2,1,4,4,3,2};
        const auto method=c.memory.read<Va>(c.memory.read<Va>(target)+slot*sizeof(Va));
        if (!method) return not_implemented;
        std::array<Va,5> args{target};
        for (unsigned i=1;i<counts[slot];++i) args[i]=c.arg(i);
        lock.unlock();
        return Word(c.callback(method,std::span(args).first(counts[slot])));
    }

    Word release(Call& c,std::unique_lock<std::mutex>& lock,std::shared_ptr<Stream> stream) {
        const auto remaining=--stream->references;
        while (!stream->references) {
            objects.erase(stream->self);
            if (stream->delegate) forward(c,lock,stream->delegate,2);
            if (!stream->parent) break;
            stream=objects.at(stream->parent);
            --stream->references;
        }
        return remaining;
    }

    // https://learn.microsoft.com/windows/win32/api/objidl/nf-objidl-istream-copyto
    // Capture arguments before reentry. A shared reference pins both the
    // source identity and backing handle if the callback drops a reference.
    Word copy(Call& c,std::unique_lock<std::mutex>& lock,const std::shared_ptr<Stream>& source) {
        const auto destination=c.arg(1), requested=c.arg(2), reads=c.arg(3), writes=c.arg(4);
        auto& m=c.memory;
        if (reads) m.write<Va>(reads,0);
        if (writes) m.write<Va>(writes,0);
        if (!destination) return bad_address;
        const auto target=m.read<Va>(m.read<Va>(destination)+4*sizeof(Va));
        if (!target) return bad_address;
        Va processed{}, written{};
        const auto length=std::min(requested,source->available());
        if (!length) return 0;
        Scratch scratch{vm,vm.allocate(std::min(length,chunk_size)+8)};
        if (!scratch.address) return no_memory;
        while (processed<length) {
            const auto count=source->read(scratch.address+8,std::min(chunk_size,length-processed));
            if (!count) break;
            processed+=count;
            if (reads) m.write(reads,processed);
            m.write<Word>(scratch.address,0);
            const std::array<Va,4> args{destination,scratch.address+8,count,scratch.address};
            lock.unlock();
            const auto result=Word(c.callback(target,args));
            lock.lock();
            const auto accepted=m.read<Word>(scratch.address);
            if (accepted>count) return write_fault;
            written+=accepted;
            if (writes) m.write(writes,written);
            if (result>>31) return result;
            if (accepted!=count) {
                if (source->storage->global() && !source->imaging) break; // the counts tell
                return write_fault;
            }
        }
        return 0;
    }

    Va invoke(std::string_view name,Call& c) {
        if (name.starts_with("IStream_")) return stream_helper(vm,name,c);
        std::unique_lock lock(mutex);
        if (name=="CreateStreamOnHGlobal") return create(c);
        if (name=="SHCreateMemStream") return memory_stream(c);
        if (name.starts_with("SHCreateStreamOnFile")) return open(c,name);
        auto& memory=c.memory;
        const auto it=objects.find(c.arg(0));
        if (name=="GetHGlobalFromStream") {
            if (!c.arg(1)) return invalid;
            memory.write<Va>(c.arg(1),0);
            if (it==objects.end() || it->second->imaging || it->second->storage->shell) return invalid;
            memory.write(c.arg(1),it->second->storage->handle);
            return 0;
        }
        if (it==objects.end()) return bad_handle;
        const auto stream=it->second;
        name.remove_prefix(prefix.size());
        unsigned slot{};
        const auto parsed=std::from_chars(name.data(),name.data()+name.size(),slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=name.data()+name.size()) return invalid;
        if (slot>=14) {
            if (slot>=slots.size() || !stream->imaging) return invalid;
            return initialize(c,lock,stream,slot);
        }
        if (slot>=3) {
            if (!stream->ready()) return not_initialized;
            if (stream->delegate) return forward(c,lock,stream->delegate,slot);
        }
        switch (slot) {
        case 0: {
            if (!c.arg(2)) return bad_pointer;
            memory.write<Va>(c.arg(2),0);
            if (!c.arg(1)) return invalid;
            const auto id=memory.read<Guid>(c.arg(1));
            if (id!=unknown && id!=sequential && id!=istream && !(stream->imaging && id==wic_stream)) return no_interface;
            memory.write(c.arg(2),stream->self);
            ++stream->references;
            return 0;
        }
        case 1: return ++stream->references;
        case 2: return release(c,lock,stream);
        case 3: case 4: {
            const auto buffer=c.arg(1), counter=c.arg(3);
            const auto count=Word(c.arg(2));
            const bool plain=stream->storage->plain;
            if (plain && slot==4 && !stream->storage->can_write()) return access_denied;
            if (counter) memory.write<Word>(counter,0);
            if (plain && !count) return 0;
            if (!buffer) return bad_address;
            if (slot==3) {
                Va actual{};
                try { actual=stream->read(buffer,count); }
                catch (const StreamError& e) { if (e.code!=owner_gone) throw; }
                if (counter) memory.write(counter,Word(actual));
                // The HGLOBAL implementation never says that it came short.
                // Shell streams and IWICStream follow S_FALSE.
                if (stream->storage->global() && !stream->imaging) return 0;
                return actual==count ? 0 : 1;
            }
            const auto before=stream->position;
            Word result;
            try { result=stream->write(buffer,count); }
            catch (...) {
                if (counter) memory.write(counter,Word(stream->position-before));
                throw;
            }
            if (counter) memory.write(counter,Word(stream->position-before));
            return result;
        }
        case 5:
            if (stream->storage->plain && Word(c.arg(2))>2) return invalid;
            return stream->seek(c.arg(1),Word(c.arg(2)),c.arg(3));
        case 6: return stream->resize(c.arg(1));
        case 7:
            if (stream->storage->plain && !c.arg(2)) {
                for (const auto count : {c.arg(3),c.arg(4)}) if (count) memory.write<Va>(count,0);
                return 0;
            }
            return copy(c,lock,stream);
        case 8:
            if (stream->storage->file && stream->storage->can_write()) stream->storage->file->flush();
            return 0;
        case 9: // Direct mode has no transacted changes to revert.
            return stream->storage->plain ? not_implemented : 0u;
        case 10: case 11: {
            if (!stream->storage->plain) return bad_function; // no region locks
            if (!c.arg(2)) { // an empty region excludes nobody
                auto& empty=stream->storage->empty_locks;
                if (slot==10) return empty.push_back(c.arg(1)), 0;
                const auto lock_at=std::ranges::find(empty,c.arg(1));
                if (lock_at==empty.end()) return lock_violation;
                return empty.erase(lock_at), 0;
            }
            auto& locks=stream->storage->file->byte_locks();
            try {
                static const std::atomic<bool> never{false};
                if (slot==10) locks.acquire(c.arg(1),c.arg(2),true,true,false,never);
                else locks.release(c.arg(1),c.arg(2));
            } catch (const FileError& e) {
                if (e.code==33 || e.code==158) return lock_violation;
                throw;
            }
            return 0;
        }
        case 12: {
            if (!c.arg(1)) return bad_address;
            if (Word(c.arg(2))>2) return bad_flag;
            Stat stat;
            stat.size=stream->size();
            if (const auto& file=stream->storage->file) {
                const auto info=file->info();
                stat.modified=info.write_time;
                stat.created=info.creation_time;
                stat.accessed=info.access_time;
                stat.mode=stream->storage->mode;
            }
            memory.write(c.arg(1),stat);
            if (stream->storage->file && !(Word(c.arg(2))&1))
                return owner.task_string(memory,c.arg(1),owner.files_->final_name(*stream->storage->file));
            return 0;
        }
        case 13:
            if (!c.arg(1)) return bad_address;
            memory.write<Va>(c.arg(1),0);
            if (stream->storage->plain) return not_implemented;
            return publish(stream->storage,stream->position,c.arg(1),stream->imaging,stream.get());
        default: return invalid;
        }
    }
};

void Com::bind_streams(const RegisterService& service) {
    streams_=std::make_shared<NativeStreams>(*this);
    for (unsigned i=0;i<streams_->slots.size();++i)
        streams_->slots[i]=service(std::string(prefix)+std::to_string(i));
}

unsigned Com::create_wic_stream(Memory& memory,Va out) {
    if (!out || !streams_) return invalid;
    memory.write<Va>(out,0);
    std::lock_guard lock(streams_->mutex);
    return streams_->publish(std::make_shared<Storage>(vm_,memory),0,out,true);
}

Va Com::stream(std::string_view name,Call& c) {
    const bool pointer=name=="SHCreateMemStream";
    if (!streams_) return pointer ? 0u : no_interface;
    try { return streams_->invoke(name,c); }
    catch (const MemoryFault&) { return pointer ? 0u : name.starts_with(prefix) ? bad_address : invalid; }
    catch (const StreamError& e) { return pointer ? 0u : name=="CreateStreamOnHGlobal" ? invalid : e.code; }
    catch (const FileError& e) { return stream_error(e.code); }
    catch (const std::bad_alloc&) { return pointer ? 0u : no_memory; }
}

} // namespace transmute::win64
