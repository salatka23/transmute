#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <string>

namespace transmute::win64 {
namespace {
using Guid = std::array<std::uint8_t,16>;
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid imalloc{2,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr unsigned invalid=0x80070057, bad_pointer=0x80004003, no_interface=0x80004002, no_memory=0x8007000e;
constexpr std::string_view allocator_prefix="COM.Malloc.";
} // namespace

void Com::bind(const RegisterService& service) {
    // Bind before starting guest threads. No loader callbacks are needed
    // under an object lock, and no private method is an exported DLL name.
    for (unsigned i=0;i<allocator_slots_.size();++i)
        allocator_slots_[i]=service(std::string(allocator_prefix)+std::to_string(i));
    bind_streams(service);
    bind_transfer(service);
    bind_classes(service);
    bind_marshal(service);
    bind_wic(service);
    bind_shell(service);
    bind_monikers(service);
    bind_storage(service);
    create_instance_=service("CoCreateInstance");
    for (unsigned i=0;i<context_slots_.size();++i)
        context_slots_[i]=service("COM.Context."+std::to_string(i));
}

Com::~Com() {
    if (allocator_) vm_.release(allocator_);
}

// Keep COM allocations on a separate guest heap. Process-heap deallocation
// cannot invalidate an outstanding task block and recycle it under a new owner.
// These helpers run with native_mutex_ held and never invoke guest code.
Va Com::heap(Memory& memory,std::string_view operation,Va value,Va size) {
    if (operation=="HeapFree" && !value) return 0;
    if (!task_heap_ && operation=="HeapAlloc") {
        const std::array<Va,3> options{};
        Call create(memory,options);
        task_heap_=vm_.dispatch("HeapCreate",create).value();
    }
    if (!task_heap_) return operation=="HeapSize" ? UINT64_MAX : 0;
    const std::array<Va,4> args{task_heap_,0,value,size};
    Call nested(memory,args);
    const auto result=vm_.dispatch(operation,nested).value();
    if (result && operation=="HeapAlloc") ++task_live_;
    if (result && operation=="HeapFree" && task_live_) --task_live_;
    return result;
}

Va Com::resize_task(Memory& memory,Va address,Va size) {
    if (!address) return heap(memory,"HeapAlloc",size);
    if (!size) {
        heap(memory,"HeapFree",address);
        return 0;
    }
    return heap(memory,"HeapReAlloc",address,size);
}

Va Com::task_string(Memory& memory,Va output,std::u16string_view value) {
    std::lock_guard lock(native_mutex_);
    Va storage{};
    try {
        memory.write<Va>(output,0);
        storage=heap(memory,"HeapAlloc",(value.size()+1)*sizeof(char16_t));
        if (!storage) return no_memory;
        memory.write(storage,value.data(),value.size()*sizeof(char16_t));
        memory.write<char16_t>(storage+2*value.size(),0);
        memory.write(output,storage);
        return 0;
    } catch (const MemoryFault&) { if (storage) heap(memory,"HeapFree",storage); return bad_pointer; }
      catch (const std::bad_alloc&) { if (storage) heap(memory,"HeapFree",storage); return no_memory; }
}

// https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-cogetmalloc
// https://learn.microsoft.com/windows/win32/api/objidl/nn-objidl-imalloc
Va Com::allocator(std::string_view name, Call& c) {
    std::lock_guard lock(native_mutex_);
    auto& m=c.memory;
    if (name=="CoTaskMemAlloc") return heap(m,"HeapAlloc",c.arg(0));
    if (name=="CoTaskMemRealloc") return resize_task(m,c.arg(0),c.arg(1));
    if (name=="CoTaskMemFree") { heap(m,"HeapFree",c.arg(0)); return 0; }
    if (name=="CoGetMalloc") {
        if (!c.arg(1)) return invalid;
        m.write<Va>(c.arg(1),0);
        if (unsigned(c.arg(0))!=1) return invalid;
        if (!allocator_slots_[0]) return no_interface;
        if (!allocator_) {
            const auto storage=vm_.allocate(sizeof(Va)+sizeof(allocator_slots_));
            if (!storage) return no_memory;
            try {
                m.write(storage,storage+8);
                m.write(storage+8,allocator_slots_);
            } catch (...) { vm_.release(storage); throw; }
            allocator_=storage;
        }
        m.write(c.arg(1),allocator_);
        ++allocator_refs_;
        return 0;
    }
    if (!allocator_ || c.arg(0)!=allocator_ || !allocator_refs_) return invalid;
    name.remove_prefix(allocator_prefix.size());
    if (name.size()!=1) return invalid;
    switch (name.front()) {
    case '0': { // QueryInterface
        if (!c.arg(2)) return bad_pointer;
        m.write<Va>(c.arg(2),0);
        if (!c.arg(1)) return invalid;
        const auto id=m.read<Guid>(c.arg(1));
        if (id!=imalloc && id!=unknown) return no_interface;
        m.write(c.arg(2),allocator_);
        ++allocator_refs_;
        return 0;
    }
    case '1': return ++allocator_refs_;
    case '2': return --allocator_refs_;
    case '3': return heap(m,"HeapAlloc",c.arg(1));
    case '4': return resize_task(m,c.arg(1),c.arg(2));
    case '5': heap(m,"HeapFree",c.arg(1)); return 0;
    case '6': return heap(m,"HeapSize",c.arg(1));
    case '7': { // DidAlloc(NULL) is the indeterminate result, not FALSE.
        const auto address=c.arg(1);
        if (!address) return UINT32_MAX;
        return heap(m,"HeapSize",address)!=UINT64_MAX;
    }
    case '8':
        // The VM already coalesces unused blocks and returns idle chunks.
        // Release the initial reservation too once no task block remains.
        if (task_heap_ && !task_live_ && heap(m,"HeapDestroy")) task_heap_=0;
        return 0;
    default: return invalid;
    }
}

} // namespace transmute::win64
