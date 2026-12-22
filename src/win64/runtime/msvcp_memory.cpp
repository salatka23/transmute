// The std::pmr resources of msvcp140_1.dll ([mem.res] in the C++ standard).
//
// MSVC compiles <memory_resource> in two modes. With /Zc:alignedNew the
// program calls the _Aligned_* functions, whose new_delete_resource passes
// an alignment above __STDCPP_DEFAULT_NEW_ALIGNMENT__ (16) to the aligned
// operator new. Without it the _Unaligned_* functions are used, and such an
// alignment cannot be satisfied, so do_allocate throws std::bad_alloc. The
// default resource pointer is one value shared by both modes.
//
// memory_resource is a polymorphic class with no data. Its Win64 vtable is
// the deleting destructor, do_allocate, do_deallocate and do_is_equal. Every
// slot is a native service that guest code calls like any virtual function.
#include "win64/runtime/service_table.hpp"

#include <bit>

namespace transmute::win64 {
namespace {

constexpr std::string_view library = "msvcp140_1.dll";
constexpr Va new_alignment = 16;

struct Resources {
    Va aligned{}, unaligned{}, null{};
    std::atomic<Va> current{}; // null selects the caller's new_delete_resource
};

} // namespace

std::span<const CoreOps::Entry> CoreOps::pmr() {
    static constexpr auto resources = [](Context& x) -> Resources& {
        std::lock_guard lock(x.r.core_mutex_);
        auto& slot = x.r.core_state_["msvcp140_1"];
        if (!slot) {
            auto made = std::make_shared<Resources>();
            // Three objects, each a vtable pointer, then three vtables.
            const Va block = x.r.vm_.allocate(3*8 + 3*4*8,true);
            if (!block) throw std::runtime_error("std::pmr resource allocation failed");
            Va object = block, table = block + 3*8;
            for (auto [target,kind] : {std::pair{&made->aligned,"aligned"},{&made->unaligned,"unaligned"},
                                       {&made->null,"null"}}) {
                *target = object;
                x.m.write(object,table);
                for (auto slot_name : {"destroy","allocate","deallocate","is_equal"}) {
                    const bool shared = std::string_view(slot_name) == "destroy" ||
                                        std::string_view(slot_name) == "is_equal";
                    x.m.write(table,x.r.register_service(library,
                        std::string("pmr.") + (shared ? "" : std::string(kind) + ".") + slot_name));
                    table += 8;
                }
                object += 8;
            }
            slot = made;
        }
        return *std::static_pointer_cast<Resources>(slot);
    };
    static constexpr auto bad_alloc = [](Context& x) -> Va {
        x.r.cxx_throw(x.t,x.c,"std::bad_alloc",x.r.cxx_symbol("text:bad_alloc"),{});
        x.completed = true;
        return 0;
    };
    // operator new(bytes) and operator new(bytes, align_val_t): allocations
    // that the CRT's free and _aligned_free release.
    static constexpr auto allocate = [](Context& x, Va alignment) -> Va {
        const std::array<Va,2> args{x.arg(1),alignment};
        Call heap(x.m,args);
        const auto block = x.r.vm_.dispatch(alignment > new_alignment ? "_aligned_malloc" : "malloc",heap).value_or(0);
        return block ? block : bad_alloc(x);
    };
    static constexpr Handler release = [](Context& x) -> Va {
        const std::array<Va,1> args{x.arg(1)};
        Call heap(x.m,args);
        x.r.vm_.dispatch("free",heap);
        return 0;
    };
    static constexpr auto exchange = [](Context& x, Va fallback) -> Va {
        const auto prior = resources(x).current.exchange(x.arg(0));
        return prior ? prior : fallback;
    };
    static constexpr auto spin = [](Context& x) -> std::mutex& {
        std::lock_guard lock(x.r.core_mutex_);
        auto& slot = x.r.core_state_["shared_ptr_lock"];
        if (!slot) slot = std::make_shared<std::mutex>();
        return *std::static_pointer_cast<std::mutex>(slot);
    };
    static constexpr Entry entries[]{
        {library,"_Aligned_new_delete_resource",[](Context& x) { return resources(x).aligned; }},
        {library,"_Unaligned_new_delete_resource",[](Context& x) { return resources(x).unaligned; }},
        {library,"null_memory_resource",[](Context& x) { return resources(x).null; }},
        {library,"_Aligned_get_default_resource",[](Context& x) {
            auto& r = resources(x);
            const auto current = r.current.load();
            return current ? current : r.aligned;
        }},
        {library,"_Unaligned_get_default_resource",[](Context& x) {
            auto& r = resources(x);
            const auto current = r.current.load();
            return current ? current : r.unaligned;
        }},
        {library,"_Aligned_set_default_resource",[](Context& x) { return exchange(x,resources(x).aligned); }},
        {library,"_Unaligned_set_default_resource",[](Context& x) { return exchange(x,resources(x).unaligned); }},
        // The lock behind atomic operations on shared_ptr. The code that runs
        // under it is a few instructions of the caller's own thread.
        {"msvcp140.dll","_Lock_shared_ptr_spin_lock",[](Context& x) -> Va { spin(x).lock(); return 0; }},
        {"msvcp140.dll","_Unlock_shared_ptr_spin_lock",[](Context& x) -> Va { spin(x).unlock(); return 0; }},
        // The resources have static storage duration; bit 0 of the deleting
        // destructor's flags would free them and is never set by a program.
        {library,"pmr.destroy",[](Context& x) { return x.arg(0); }},
        {library,"pmr.is_equal",[](Context& x) { return Va{x.arg(0) == x.arg(1)}; }},
        {library,"pmr.aligned.allocate",[](Context& x) {
            const auto alignment = x.arg(2);
            if (alignment > new_alignment && !std::has_single_bit(alignment)) return bad_alloc(x);
            return allocate(x,alignment);
        }},
        {library,"pmr.unaligned.allocate",[](Context& x) {
            return x.arg(2) > new_alignment ? bad_alloc(x) : allocate(x,0);
        }},
        {library,"pmr.null.allocate",[](Context& x) { return bad_alloc(x); }},
        {library,"pmr.aligned.deallocate",release},
        {library,"pmr.unaligned.deallocate",release},
        {library,"pmr.null.deallocate",[](Context&) { return Va{}; }},
    };
    return entries;
}

} // namespace transmute::win64
