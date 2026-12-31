#include "win64/runtime/stl_sync.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/threads.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <chrono>
#include <limits>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Op = UserSync::Op;
constexpr unsigned ok=0, no_memory=1, timed_out=2, busy=3, error=4;
constexpr unsigned infinite=UINT32_MAX;

// Public x64 ABI storage. The object can be initialized in guest code at
// compile time. Never use an address in it as a native mutex or thread ID.
constexpr unsigned mutex_size=80, cv_size=72, srw_offset=16, cv_offset=8;
constexpr unsigned owner_offset=72, recursive=0x100;
struct Owner { unsigned id, count; };
static_assert(sizeof(Owner)==8);

// Absolute UTC deadlines have 64-bit seconds followed by 32-bit nanoseconds.
// Round a positive sub-millisecond wait up, without overflowing for dates
// outside the range of a host nanosecond time_point.
unsigned remaining(Memory& memory,Va deadline) {
    using namespace std::chrono;
    const auto now=system_clock::now().time_since_epoch();
    const auto whole=duration_cast<seconds>(now);
    const auto secs=memory.read<std::int64_t>(deadline);
    const auto nanos=memory.read<std::int32_t>(deadline+8);
    if (secs<whole.count()) return 0;
    if (secs>whole.count()+infinite/1000+1) return infinite-1;
    const auto diff=seconds(secs-whole.count())+nanoseconds(nanos)-(now-whole);
    return static_cast<unsigned>(std::clamp<std::int64_t>(ceil<milliseconds>(diff).count(),0,infinite-1));
}

struct Services {
    Memory& memory;
    ThreadApi& threads;
    unsigned tid;

    Va invoke(Name name,std::initializer_list<Va> args,unsigned* failure=nullptr) {
        Call request(memory,{args.begin(),args.size()});
        const auto result=threads.dispatch(name,request);
        if (failure) *failure=result ? request.error() : 6;
        return result.value_or(0);
    }

    Va sync(Op op,std::initializer_list<Va> args,unsigned* failure=nullptr) {
        Call request(memory,{args.begin(),args.size()});
        const auto result=threads.user_sync(op,request);
        if (failure) *failure=request.error();
        return result;
    }

    bool owns(Va mutex) const {
        auto owner=memory.read<Owner>(mutex+owner_offset);
        return owner.id==tid && owner.count;
    }

    unsigned unlock(Va mutex) {
        auto owner=memory.read<Owner>(mutex+owner_offset);
        if (owner.id!=tid || !owner.count) return error;
        if (!--owner.count) owner.id=UINT32_MAX;
        memory.write(mutex+owner_offset,owner);
        if (!owner.count) sync(Op::ReleaseExclusive,{mutex+srw_offset});
        return ok;
    }

    unsigned lock(Va mutex,bool attempt,Va deadline) {
        const auto state=mutex+owner_offset;
        const auto mode=memory.read<unsigned>(mutex);
        const auto owner=memory.read<Owner>(state);
        if (owner.id==tid && owner.count) {
            if (!(mode&recursive) || owner.count>=INT32_MAX) return deadline ? timed_out : busy;
            memory.write(state,Owner{tid,owner.count+1});
            return ok;
        }
        memory.check_write(state,sizeof(Owner));
        unsigned failure{};
        for (;;) {
            if (sync(attempt || deadline ? Op::TryAcquireExclusive : Op::AcquireExclusive,
                     {mutex+srw_offset},&failure)) break;
            if (failure) return error;
            if (!deadline) return busy;
            if (!remaining(memory,deadline)) return timed_out;
            // Keep a timed retry interruptible by the guest process's
            // shutdown protocol. The ordinary blocking path never polls.
            invoke("Sleep",{1});
        }
        memory.write(state,Owner{tid,1});
        return ok;
    }

    unsigned wait(Va condition,Va mutex,unsigned timeout) {
        const auto state=mutex+owner_offset;
        const auto owner=memory.read<Owner>(state);
        if (owner.id!=tid || owner.count!=1) return error;
        memory.write(state,Owner{UINT32_MAX,0});
        unsigned failure{};
        const auto result=sync(Op::SleepLock,{condition+cv_offset,mutex+srw_offset,timeout,0},&failure);
        // A timeout also returns with the lock owned by this thread.
        memory.write(state,owner);
        return result ? ok : failure==1460 ? timed_out : error;
    }
};

} // namespace

bool StlSync::supports(Name name) {
    constexpr Name names[]{
        "_Mtx_init_in_situ","_Mtx_destroy_in_situ","_Mtx_init","_Mtx_destroy","_Mtx_current_owns",
        "_Mtx_lock","_Mtx_trylock","_Mtx_timedlock","_Mtx_unlock","_Cnd_init_in_situ","_Cnd_init",
        "_Cnd_destroy_in_situ","_Cnd_destroy","_Cnd_wait","_Cnd_timedwait","_Cnd_signal","_Cnd_broadcast",
        "_Cnd_register_at_thread_exit","_Cnd_unregister_at_thread_exit","_Cnd_do_broadcast_at_thread_exit",
        "_Thrd_create","_Thrd_start","_Thrd_join","_Thrd_detach","_Thrd_sleep","_Xtime_get_ticks",
        "_Smtx_lock_shared","_Smtx_unlock_shared","_Smtx_try_lock_shared",
        "_Smtx_lock_exclusive","_Smtx_unlock_exclusive","_Smtx_try_lock_exclusive"
    };
    return std::ranges::find(names,name)!=std::end(names);
}

void StlSync::discard(unsigned tid) {
    std::lock_guard guard(lock_);
    pending_.erase(tid);
}

void StlSync::thread_exit(ThreadApi& threads,unsigned tid) {
    std::vector<Notification> todo;
    {
        std::lock_guard guard(lock_);
        auto entry=pending_.extract(tid);
        if (!entry.empty()) todo=std::move(entry.mapped());
    }
    Services api{memory_,threads,tid};
    for (auto item:todo) {
        if (item.ready) memory_.write<unsigned>(item.ready,1);
        api.unlock(item.mutex);
        api.sync(Op::WakeAll,{item.condition+cv_offset});
    }
}

Va StlSync::dispatch(Name name,Call& c,ThreadApi& threads,unsigned tid) {
    Services api{memory_,threads,tid};
    if (name=="_Xtime_get_ticks") {
        using ticks=std::chrono::duration<std::int64_t,std::ratio<1,10'000'000>>;
        return std::chrono::duration_cast<ticks>(std::chrono::system_clock::now().time_since_epoch()).count();
    }
    if (name=="_Cnd_do_broadcast_at_thread_exit") { thread_exit(threads,tid); return 0; }
    const auto p=c.arg(0);
    if (name=="_Cnd_register_at_thread_exit") {
        std::lock_guard guard(lock_);
        pending_[tid].push_back({p,c.arg(1),c.arg(2)});
        return 0;
    }
    if (name=="_Cnd_unregister_at_thread_exit") {
        std::lock_guard guard(lock_);
        if (auto it=pending_.find(tid);it!=pending_.end())
            std::erase_if(it->second,[p](auto item){return item.mutex==p;});
        return 0;
    }
    if (name=="_Thrd_create" || name=="_Thrd_start") {
        memory_.check_write(p,12);
        const auto token=api.invoke("CreateThread",{0,0,c.arg(1),c.arg(2),0,p+8});
        if (!token) return error;
        memory_.write(p,token);
        return ok;
    }
    if (name=="_Thrd_join" || name=="_Thrd_detach") {
        // The 16-byte Win64 value parameter is passed indirectly.
        const auto token=memory_.read<Va>(p);
        if (!token || !api.invoke("GetThreadId",{token})) return error;
        if (name=="_Thrd_join") {
            if (api.invoke("GetThreadId",{token})==tid) return error;
            unsigned failure{};
            if (api.invoke("WaitForSingleObject",{token,infinite},&failure) || failure) return error;
            if (c.arg(1) && !api.invoke("GetExitCodeThread",{token,c.arg(1)})) return error;
        }
        return api.invoke("CloseHandle",{token}) ? ok : error;
    }
    if (name=="_Thrd_sleep") {
        while (auto delay=remaining(memory_,p)) api.invoke("Sleep",{delay});
        return 0;
    }
    if (name.starts_with("_Smtx_")) {
        const auto shared=name.ends_with("_shared");
        if (name.starts_with("_Smtx_try_"))
            return api.sync(shared ? Op::TryAcquireShared : Op::TryAcquireExclusive,{p});
        if (name.starts_with("_Smtx_unlock_"))
            return api.sync(shared ? Op::ReleaseShared : Op::ReleaseExclusive,{p});
        return api.sync(shared ? Op::AcquireShared : Op::AcquireExclusive,{p});
    }
    const bool mutex=name.starts_with("_Mtx_");
    if (name.ends_with("_init") || name.ends_with("_init_in_situ")) {
        const bool heap=name.ends_with("_init");
        const auto size=mutex ? mutex_size : cv_size;
        memory_.check_write(p,heap ? sizeof(Va) : size);
        const Va addr=heap ? vm_.allocate(size,true) : p;
        if (!addr) return no_memory;
        if (mutex) {
            memory_.write<unsigned>(addr,c.arg(1));
            memory_.write(addr+owner_offset,Owner{UINT32_MAX,0});
            api.sync(Op::InitializeLock,{addr+srw_offset});
        } else api.sync(Op::InitializeCondition,{addr+cv_offset});
        if (heap) memory_.write(p,addr);
        return ok;
    }
    if (name.ends_with("_destroy_in_situ")) return ok; // Inline SRW and CV storage needs no destructor.
    if (name.ends_with("_destroy")) return vm_.release(p) ? ok : error;
    if (name=="_Mtx_current_owns") return api.owns(p);
    if (name=="_Mtx_unlock") return api.unlock(p);
    if (name=="_Mtx_lock" || name=="_Mtx_trylock" || name=="_Mtx_timedlock")
        return api.lock(p,name=="_Mtx_trylock",name=="_Mtx_timedlock" ? c.arg(1) : 0);
    if (name=="_Cnd_wait" || name=="_Cnd_timedwait")
        return api.wait(p,c.arg(1),name=="_Cnd_wait" ? infinite : remaining(memory_,c.arg(2)));
    if (name=="_Cnd_signal" || name=="_Cnd_broadcast") {
        api.sync(name=="_Cnd_signal" ? Op::WakeOne : Op::WakeAll,{p+cv_offset});
        return ok;
    }
    throw std::logic_error("unrecognized MSVCP synchronization operation");
}

} // namespace transmute::win64
