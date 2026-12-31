#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <utility>

namespace transmute::win64 {
namespace {
using Guid=std::array<std::uint8_t,16>;
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid factory{1,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr unsigned no_interface=0x80004002, invalid=0x80070057, bad_pointer=0x80004003;
constexpr unsigned no_class=0x80040111, no_aggregation=0x80040110, no_memory=0x8007000e;
constexpr std::string_view prefix="COM.Factory.";
} // namespace

// Process-local native implementations follow the same IClassFactory and
// QueryInterface sequence as guest in-process DLLs. No system COM registry
// or host pointers are visible to the caller.
struct Com::BuiltinClasses {
    struct Entry {
        AggregateConstructor create;
        bool aggregates{};
        unsigned locks{};
    };
    struct Factory {
        VirtualMemory& vm;
        Entry& entry;
        Va address{};
        unsigned refs{1};
        Factory(VirtualMemory& vm,Entry& entry) : vm(vm),entry(entry) {}
        ~Factory() { if (address) vm.release(address); }
    };
    VirtualMemory& vm;
    Va get_class_object{};
    std::array<Va,5> slots{};
    std::map<Guid,Entry> classes;
    std::map<Va,std::shared_ptr<Factory>> factories;
    std::mutex mutex;
    explicit BuiltinClasses(VirtualMemory& vm) : vm(vm) {}

    Va invoke(std::string_view name,Call& c) {
        auto& m=c.memory;
        std::unique_lock lock(mutex);
        if (name=="COM.Factory.Get") {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            const auto clsid=m.read<Guid>(c.arg(0)), iid=m.read<Guid>(c.arg(1));
            const auto it=classes.find(clsid);
            if (it==classes.end()) return no_class;
            if (iid!=factory && iid!=unknown) return no_interface;
            auto object=std::make_shared<Factory>(vm,it->second);
            object->address=vm.allocate(8+sizeof(slots));
            const auto address=object->address;
            if (!address) return no_memory;
            m.write(address,address+8);
            m.write(address+8,slots);
            factories.emplace(address,object);
            try { m.write(c.arg(2),address); }
            catch (...) { factories.erase(address); throw; }
            return 0;
        }
        const auto it=factories.find(c.arg(0));
        if (it==factories.end()) return invalid;
        const auto object=it->second;
        name.remove_prefix(prefix.size());
        if (name=="0") {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            const auto iid=m.read<Guid>(c.arg(1));
            if (iid!=unknown && iid!=factory) return no_interface;
            m.write(c.arg(2),object->address);
            ++object->refs;
            return 0;
        }
        if (name=="1") return ++object->refs;
        if (name=="2") {
            if (!--object->refs) factories.erase(it);
            return object->refs;
        }
        if (name=="3") {
            const auto out=c.arg(3);
            if (!out) return bad_pointer;
            m.write<Va>(out,0);
            if (c.arg(1) && !object->entry.aggregates) return no_aggregation;
            const auto iid=m.read<Guid>(c.arg(2));
            // Constructors may call a guest interface or start another
            // activation. Keep the factory alive without holding its lock.
            lock.unlock();
            return object->entry.create(c,iid,c.arg(1),out);
        }
        if (name=="4") {
            auto& count=object->entry.locks;
            if (unsigned(c.arg(1))) ++count;
            else if (count) --count;
            else return 1;
            return 0;
        }
        return invalid;
    }
};

void Com::bind_classes(const RegisterService& service) {
    builtins_=std::make_shared<BuiltinClasses>(vm_);
    builtins_->get_class_object=service("COM.Factory.Get");
    for (unsigned i=0;i<builtins_->slots.size();++i)
        builtins_->slots[i]=service(std::string(prefix)+std::to_string(i));
}

void Com::add_class(const Guid& clsid,Constructor creator) {
    // The runtime finishes registration before publishing the class table.
    builtins_->classes.emplace(clsid,BuiltinClasses::Entry{
        [creator=std::move(creator)](Call& c,const Guid& iid,Va,Va out) { return creator(c,iid,out); }});
}

void Com::add_aggregate_class(const Guid& clsid,AggregateConstructor creator) {
    builtins_->classes.emplace(clsid,BuiltinClasses::Entry{std::move(creator),true});
}

Va Com::builtin_entry(const Guid& clsid) const {
    return builtins_ && builtins_->classes.contains(clsid) ? builtins_->get_class_object : 0;
}

Va Com::builtin_call(std::string_view name,Call& c) {
    if (!builtins_) return no_class;
    try { return builtins_->invoke(name,c); }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const std::bad_alloc&) { return no_memory; }
}

} // namespace transmute::win64
