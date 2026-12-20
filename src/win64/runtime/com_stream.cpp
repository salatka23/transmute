#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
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
constexpr Word wrong_state=0x88982f04, not_initialized=0x88982f0c, not_implemented=0x80004001;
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
// The movable guest handle, including all GlobalLock and GlobalReAlloc
// bookkeeping, is shared by the stream and clones. No host storage aliases it.
struct Storage {
    VirtualMemory& vm;
    Memory& memory;
    Va handle{};
    Va borrowed{},capacity{};
    bool owner{};
    Storage(VirtualMemory& vm, Memory& memory) : vm(vm), memory(memory) {}

    Va call(std::string_view name,Va value=0,Va flags=0) const {
        const std::array args{handle,value,flags};
        Call nested(memory,args);
        const auto result=vm.dispatch(name,nested).value();
        if (name=="GlobalSize" && nested.error()) throw StreamError{bad_handle};
        return result;
    }

    ~Storage() { if (owner && handle) call("GlobalFree"); }
    Va size() const { return borrowed ? capacity : call("GlobalSize"); }
    Word resize(Va bytes) const {
        // This memory-stream implementation uses a 32-bit backing size.
        if (bytes>UINT32_MAX) return bad_function;
        if (bytes==size()) return 0;
        if (borrowed) return medium_full;
        return call("GlobalReAlloc",bytes,movable_zeroed)==handle ? 0u : medium_full;
    }

    struct Access {
        const Storage& storage;
        const Va address;
        explicit Access(const Storage& storage)
            : storage(storage), address(storage.borrowed ? storage.borrowed : storage.call("GlobalLock")) {
            if (!address || address==storage.handle) throw StreamError{bad_handle};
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

// At most one bounded transfer buffer per operation. Check all guest
// destination pages before publishing any part of a cross-page read.
void copy_bytes(Memory& memory,Va to,Va from,Va count) {
    if (!count) return;
    memory.check_write(to,count);
    std::vector<std::uint8_t> buffer(std::min(count,chunk_size));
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
    bool ready() const { return delegate || storage->handle || storage->borrowed; }
    Va size() const {
        const auto length=storage->size();
        return base<length ? std::min(length-base,limit) : 0;
    }
    Word resize(Va bytes) const {
        if (parent) return bytes==size() ? 0u : medium_full;
        return storage->resize(bytes);
    }
    Va available() const {
        const auto length=size();
        return position<length ? length-position : 0;
    }
    Va read(Va destination,Va requested) {
        const auto count=std::min(requested,available());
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
        if (!count) return 0;
        if (position>UINT32_MAX-count) return medium_full;
        auto& memory=storage->memory;
        // Preflight one byte on every source page before resizing. A
        // failing write must not leave the stream extended or advanced.
        check_source(memory,source,count);
        if (position+count>size()) {
            if (const auto hr=resize(position+count)) return hr;
        }
        Storage::Access access(*storage);
        copy_bytes(memory,access.address+base+position,source,count);
        position+=count;
        return 0;
    }
    Word seek(Va distance,Word origin,Va out) {
        if (origin>2) return bad_function;
        // SEEK_SET interprets the 64-bit displacement as unsigned.
        Va next=distance;
        if (origin) {
            const auto anchor=origin==1 ? position : size();
            next+=anchor;
            if (distance>>63 ? next>anchor : next<anchor) return bad_function;
        }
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
} // namespace

struct Com::NativeStreams {
    VirtualMemory& vm;
    std::mutex mutex;
    std::array<Va,18> slots{};
    std::map<Va,std::shared_ptr<Stream>> objects;

    explicit NativeStreams(VirtualMemory& vm) : vm(vm) {}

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
        } else {
            Storage::Access check(*storage);
            if (storage->size()>UINT32_MAX) return invalid;
        }
        const auto result=publish(storage,0,out);
        if (!result) storage->owner=Word(c.arg(1))!=0;
        return result;
    }

    // https://learn.microsoft.com/windows/win32/api/wincodec/nf-wincodec-iwicstream-initializefrommemory
    // A caller-owned buffer is a live alias, never a GlobalAlloc handle. The
    // guest can revoke it at any time, so revalidate individual transfers.
    Word initialize(Call& c,std::unique_lock<std::mutex>& lock,const std::shared_ptr<Stream>& stream,unsigned slot) {
        if (stream->ready() || stream->initializing) return wrong_state;
        if (slot==15) return not_implemented; // filename streams require a prefix file handle
        const auto source=c.arg(1);
        if (!source) return invalid;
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
            if (accepted!=count) return write_fault;
        }
        return 0;
    }

    Va invoke(std::string_view name,Call& c) {
        std::unique_lock lock(mutex);
        if (name=="CreateStreamOnHGlobal") return create(c);
        auto& memory=c.memory;
        const auto it=objects.find(c.arg(0));
        if (name=="GetHGlobalFromStream") {
            if (!c.arg(1)) return invalid;
            memory.write<Va>(c.arg(1),0);
            if (it==objects.end() || it->second->imaging) return invalid;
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
            if (counter) memory.write<Word>(counter,0);
            if (!buffer) return bad_address;
            if (slot==3) {
                const auto actual=stream->read(buffer,count);
                if (counter) memory.write(counter,Word(actual));
                return actual==count ? 0 : 1;
            }
            const auto result=stream->write(buffer,count);
            if (!result && counter) memory.write(counter,count);
            return result;
        }
        case 5: return stream->seek(c.arg(1),Word(c.arg(2)),c.arg(3));
        case 6: return stream->resize(c.arg(1));
        case 7: return copy(c,lock,stream);
        case 8: case 9: return 0; // direct mode, writes are already committed
        case 10: case 11: return bad_function; // no region locks
        case 12: {
            if (!c.arg(1)) return bad_address;
            if (Word(c.arg(2))>2) return bad_flag;
            Stat stat;
            stat.size=stream->size();
            memory.write(c.arg(1),stat);
            return 0;
        }
        case 13:
            if (!c.arg(1)) return bad_address;
            memory.write<Va>(c.arg(1),0);
            return publish(stream->storage,stream->position,c.arg(1),stream->imaging,stream.get());
        default: return invalid;
        }
    }
};

void Com::bind_streams(const RegisterService& service) {
    streams_=std::make_shared<NativeStreams>(vm_);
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
    if (!streams_) return no_interface;
    try { return streams_->invoke(name,c); }
    catch (const MemoryFault&) { return name.starts_with(prefix) ? bad_address : invalid; }
    catch (const StreamError& e) { return name=="CreateStreamOnHGlobal" ? invalid : e.code; }
    catch (const std::bad_alloc&) { return no_memory; }
}

} // namespace transmute::win64
