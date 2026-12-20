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
constexpr Word invalid=0x80070057, bad_pointer=0x80004003, no_interface=0x80004002, no_memory=0x8007000e;
constexpr Word bad_function=0x80030001, bad_handle=0x80030006, bad_address=0x80030009;
constexpr Word write_fault=0x8003001d, medium_full=0x80030070, bad_flag=0x800300ff;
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
    Va size() const { return call("GlobalSize"); }
    Word resize(Va bytes) const {
        // This memory-stream implementation uses a 32-bit backing size.
        if (bytes>UINT32_MAX) return bad_function;
        if (bytes==size()) return 0;
        return call("GlobalReAlloc",bytes,movable_zeroed)==handle ? 0u : medium_full;
    }

    struct Access {
        const Storage& storage;
        const Va address;
        explicit Access(const Storage& storage)
            : storage(storage), address(storage.call("GlobalLock")) {
            if (!address || address==storage.handle) throw StreamError{bad_handle};
        }
        ~Access() { storage.call("GlobalUnlock"); }
    };
};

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
    explicit Stream(std::shared_ptr<Storage> backing) : storage(std::move(backing)) {}
    ~Stream() { if (self) storage->vm.release(self); }
    Va available() const {
        const auto length=storage->size();
        return position<length ? length-position : 0;
    }
    Va read(Va destination,Va requested) {
        const auto count=std::min(requested,available());
        if (count) {
            Storage::Access access(*storage);
            copy_bytes(storage->memory,destination,access.address+position,count);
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
        if (source>UINT64_MAX-count) return bad_address;
        for (Va at=source;at<source+count;) {
            memory.read<std::uint8_t>(at);
            at+=std::min(page_size-at%page_size,source+count-at);
        }
        if (position+count>storage->size()) {
            if (const auto hr=storage->resize(position+count)) return hr;
        }
        Storage::Access access(*storage);
        copy_bytes(memory,access.address+position,source,count);
        position+=count;
        return 0;
    }
    Word seek(Va distance,Word origin,Va out) {
        if (origin>2) return bad_function;
        // SEEK_SET interprets the 64-bit displacement as unsigned.
        Va next=distance;
        if (origin) {
            const auto base=origin==1 ? position : storage->size();
            next+=base;
            if (distance>>63 ? next>base : next<base) return bad_function;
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
    std::array<Va,14> slots{};
    std::map<Va,std::shared_ptr<Stream>> objects;

    explicit NativeStreams(VirtualMemory& vm) : vm(vm) {}

    Word publish(const std::shared_ptr<Storage>& storage,Va position,Va out) {
        auto object=std::make_shared<Stream>(storage);
        object->position=position;
        object->self=vm.allocate(sizeof(Va)+sizeof(slots));
        const auto address=object->self;
        if (!address) return no_memory;
        auto& memory=storage->memory;
        memory.write(address,address+8);
        memory.write(address+8,slots);
        if (!objects.emplace(address,object).second) return no_memory;
        try { memory.write(out,address); }
        catch (...) { objects.erase(address); throw; }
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
            if (it==objects.end()) return invalid;
            memory.write(c.arg(1),it->second->storage->handle);
            return 0;
        }
        if (it==objects.end()) return bad_handle;
        const auto stream=it->second;
        name.remove_prefix(prefix.size());
        unsigned slot{};
        const auto parsed=std::from_chars(name.data(),name.data()+name.size(),slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=name.data()+name.size()) return invalid;
        switch (slot) {
        case 0: {
            if (!c.arg(2)) return bad_pointer;
            memory.write<Va>(c.arg(2),0);
            if (!c.arg(1)) return invalid;
            const auto id=memory.read<Guid>(c.arg(1));
            if (id!=unknown && id!=sequential && id!=istream) return no_interface;
            memory.write(c.arg(2),stream->self);
            ++stream->references;
            return 0;
        }
        case 1: return ++stream->references;
        case 2:
            if (!--stream->references) objects.erase(it);
            return stream->references;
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
        case 6: return stream->storage->resize(c.arg(1));
        case 7: return copy(c,lock,stream);
        case 8: case 9: return 0; // direct mode, writes are already committed
        case 10: case 11: return bad_function; // no region locks
        case 12: {
            if (!c.arg(1)) return bad_address;
            if (Word(c.arg(2))>2) return bad_flag;
            Stat stat;
            stat.size=stream->storage->size();
            memory.write(c.arg(1),stat);
            return 0;
        }
        case 13:
            if (!c.arg(1)) return bad_address;
            memory.write<Va>(c.arg(1),0);
            return publish(stream->storage,stream->position,c.arg(1));
        default: return invalid;
        }
    }
};

void Com::bind_streams(const RegisterService& service) {
    streams_=std::make_shared<NativeStreams>(vm_);
    for (unsigned i=0;i<streams_->slots.size();++i)
        streams_->slots[i]=service(std::string(prefix)+std::to_string(i));
}

Va Com::stream(std::string_view name,Call& c) {
    if (!streams_) return no_interface;
    try { return streams_->invoke(name,c); }
    catch (const MemoryFault&) { return name.starts_with(prefix) ? bad_address : invalid; }
    catch (const StreamError& e) { return name=="CreateStreamOnHGlobal" ? invalid : e.code; }
    catch (const std::bad_alloc&) { return no_memory; }
}

} // namespace transmute::win64
