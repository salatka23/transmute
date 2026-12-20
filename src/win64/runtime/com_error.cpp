#include "win64/runtime/automation.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <charconv>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
using Guid=std::array<std::uint8_t,16>;
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid reader{0x20,0xb1,0xf2,0x1c,0x7d,0x54,0x1b,0x10,0x8e,0x65,8,0,0x2b,0x2b,0xd1,0x19};
constexpr Guid writer{0x40,0x33,0xf0,0x22,0x7d,0x54,0x1b,0x10,0x8e,0x65,8,0,0x2b,0x2b,0xd1,0x19};
constexpr Word invalid=0x80070057,bad_pointer=0x80004003,no_interface=0x80004002;
constexpr Word no_memory=0x8007000e,unexpected=0x8000ffff,dispatch_exception=0x80020009;
constexpr std::string_view prefix="AUTO.Error.";

struct Exception {
    std::uint16_t code{},reserved{};
    Word pad{};
    std::array<Va,3> strings{};
    Word help_context{},pad2{};
    Va reserved_pointer{},deferred{};
    Word status{},pad3{};
};
static_assert(sizeof(Exception)==64 && offsetof(Exception,status)==56);

Va method(Memory& memory,Va object,unsigned slot) {
    const auto table=memory.read<Va>(object);
    return table && table<=UINT64_MAX-8*slot ? memory.read<Va>(table+8*slot) : 0;
}

void release_object(Call& c,Va self) {
    if (const auto target=method(c.memory,self,2)) c.callback(target,std::array{self});
}
} // namespace

// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-createerrorinfo
// ICreateErrorInfo and IErrorInfo are separate guest interface pointers into
// one object. IUnknown identity, the refcount and the field storage are shared.
struct Automation::Errors {
    Automation& owner;
    std::array<Va,8> methods{};
    std::mutex mutex;
    struct Object {
        VirtualMemory& vm;
        Va base{};
        Word refs{1},context{};
        Guid guid{};
        std::array<std::optional<std::u16string>,3> text;
        explicit Object(VirtualMemory& vm) : vm(vm) {}
        ~Object() { if (base) vm.release(base); }
    };
    struct Stored {
        Va object{},generation{};
    };
    std::map<Va,std::unique_ptr<Object>> objects;
    std::map<Va,Stored> slots;
    std::set<Va> closing;
    Va publication{};

    explicit Errors(Automation& owner) : owner(owner) {}

    Word create(Memory& m,Va output) {
        if (!output) return bad_pointer;
        m.write<Va>(output,0);
        auto object=std::make_unique<Object>(owner.vm_);
        const auto address=object->base=owner.vm_.allocate(16+sizeof(methods));
        if (!address) return no_memory;
        m.write(address,std::array{address+16,address+16});
        m.write(address+16,methods);
        std::lock_guard lock(mutex);
        objects.emplace(address,std::move(object));
        try { m.write(output,address); }
        catch (...) { objects.erase(address); throw; }
        return 0;
    }

    Word property(Memory& m,Object& object,bool write,unsigned slot,Va argument) {
        if (slot==7) {
            if (write) object.context=Word(argument);
            else if (!argument) return bad_pointer;
            else m.write(argument,object.context);
            return 0;
        }
        if (slot==3) {
            if (!argument) return bad_pointer;
            if (write) object.guid=m.read<Guid>(argument);
            else m.write(argument,object.guid);
            return 0;
        }
        auto& text=object.text[slot-4];
        if (write) {
            if (!argument) { text.reset(); return 0; }
            std::u16string value;
            for (unsigned i=0;i<65536;++i) {
                if (argument>UINT64_MAX-2*i) return bad_pointer;
                const auto ch=m.read<char16_t>(argument+2*i);
                if (!ch) { text=std::move(value); return 0; }
                value.push_back(ch);
            }
            return invalid;
        }
        if (!argument) return bad_pointer;
        m.write<Va>(argument,0);
        if (!text) return 0;
        const auto bytes=text->size()*2;
        const auto value=owner.alloc_string(m,0,bytes);
        if (!value) return no_memory;
        try {
            if (bytes) m.write(value,text->data(),bytes);
            m.write(argument,value);
        } catch (...) { owner.free_string(m,value); throw; }
        return 0;
    }

    Word call(std::string_view name,Call& c) {
        name.remove_prefix(prefix.size());
        unsigned slot{};
        const auto end=name.data()+name.size();
        const auto parsed=std::from_chars(name.data(),end,slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=end || slot>=methods.size()) return invalid;
        const auto self=c.arg(0);
        std::lock_guard lock(mutex);
        auto it=objects.find(self);
        const bool write=it!=objects.end();
        if (!write) it=objects.find(self-8);
        if (it==objects.end()) return invalid;
        auto& object=*it->second;
        if (!slot) {
            const auto output=c.arg(2);
            if (!output || !c.arg(1)) return bad_pointer;
            c.memory.write<Va>(output,0);
            const auto id=c.memory.read<Guid>(c.arg(1));
            if (id!=reader && id!=writer && id!=unknown) return no_interface;
            c.memory.write(output,object.base+(id==reader ? 8 : 0));
            ++object.refs;
            return 0;
        }
        if (slot==1) return ++object.refs;
        if (slot==2) {
            const auto count=--object.refs;
            if (!count) objects.erase(it);
            return count;
        }
        return property(c.memory,object,write,slot,c.arg(1));
    }

    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-geterrorinfo
    // Ownership transfers only after the guest pointer was written. Failed
    // retrieves keep the slot, and a successful retrieve adds no reference.
    Word get(Memory& m,Va teb,Va output) {
        if (!output) return bad_pointer;
        std::lock_guard lock(mutex);
        const auto it=slots.find(teb);
        m.write<Va>(output,it==slots.end() ? 0 : it->second.object);
        if (it==slots.end()) return 1;
        slots.erase(it);
        return 0;
    }

    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-seterrorinfo
    // External IUnknown methods may recursively change the same slot. Never
    // hold the slot or interface lock across guest control transfers.
    Word set(Call& c,Va teb,Va value) {
        if (value) {
            {
                std::lock_guard lock(mutex);
                if (closing.contains(teb)) return unexpected;
            }
            const auto retain=method(c.memory,value,1);
            if (!retain || !method(c.memory,value,2)) return bad_pointer;
            c.callback(retain,std::array{value});
        }
        Va previous{};
        try {
            std::lock_guard lock(mutex);
            if (value) {
                auto& slot=slots[teb];
                previous=slot.object;
                slot={value,++publication};
            } else if (auto it=slots.find(teb);it!=slots.end()) {
                previous=it->second.object;
                slots.erase(it);
            }
        } catch (...) {
            if (value) release_object(c,value);
            throw;
        }
        if (previous) release_object(c,previous);
        return 0;
    }

    void leave(Va teb,Call* cleanup) {
        Va previous{};
        {
            std::lock_guard lock(mutex);
            auto it=slots.find(teb);
            if (it==slots.end()) return;
            previous=it->second.object;
            slots.erase(it);
            if (!cleanup) {
                // A forced stop can no longer run arbitrary guest Release
                // code. Native objects still have a known local lifetime.
                auto found=objects.find(previous-8);
                if (found==objects.end()) found=objects.find(previous);
                if (found!=objects.end() && !--found->second->refs) objects.erase(found);
                return;
            }
            closing.insert(teb);
        }
        try { release_object(*cleanup,previous); }
        catch (...) { std::lock_guard lock(mutex); closing.erase(teb); throw; }
        std::lock_guard lock(mutex);
        closing.erase(teb);
    }

    Va generation(Va teb) {
        std::lock_guard lock(mutex);
        auto it=slots.find(teb);
        return it==slots.end() ? 0 : it->second.generation;
    }

    // https://learn.microsoft.com/windows/win32/api/oaidl/nf-oaidl-itypeinfo-invoke
    // A failed VT_HRESULT method can leave an external IErrorInfo. Invoke its
    // getters through its guest vtable, transferring the resulting BSTRs to
    // the EXCEPINFO caller. Unrelated errors predating this call stay put.
    Word exception(Call& c,Va teb,Va before,Word status,Va output) {
        if (!(status&0x80000000u) || !output) return status;
        auto& m=c.memory;
        m.check_write(output,sizeof(Exception));
        Exception detail;
        detail.status=status;
        Va object{},scratch{};
        {
            std::lock_guard lock(mutex);
            auto it=slots.find(teb);
            if (it!=slots.end() && it->second.generation!=before) {
                object=it->second.object;
                slots.erase(it);
            }
        }
        try {
            if (object) {
                scratch=owner.vm_.allocate(8,true);
                if (!scratch) throw std::bad_alloc();
                for (unsigned slot=4;slot<=7;++slot) {
                    const auto getter=method(m,object,slot);
                    m.write<Va>(scratch,0);
                    if (!getter || Word(c.callback(getter,std::array{object,scratch}))) continue;
                    if (slot==7) detail.help_context=m.read<Word>(scratch);
                    else detail.strings[slot-4]=m.read<Va>(scratch);
                }
                owner.vm_.release(std::exchange(scratch,0));
                release_object(c,std::exchange(object,0));
            }
            m.write(output,detail);
        } catch (...) {
            if (scratch) owner.vm_.release(scratch);
            for (auto value : detail.strings) if (value) owner.free_string(m,value);
            if (object) release_object(c,object);
            throw;
        }
        return dispatch_exception;
    }
};

void Automation::bind_errors(const RegisterService& service) {
    auto info=std::make_shared<Errors>(*this);
    for (unsigned slot=0;slot<info->methods.size();++slot)
        info->methods[slot]=service(std::string(prefix)+std::to_string(slot));
    errors_=std::move(info);
}

Va Automation::error_api(std::string_view name,Call& c,Va teb) {
    if (!errors_) return no_interface;
    try {
        if (name.starts_with(prefix)) return errors_->call(name,c);
        if (name=="CreateErrorInfo") return errors_->create(c.memory,c.arg(0));
        if (Word(c.arg(0))) return invalid;
        if (name=="SetErrorInfo") return errors_->set(c,teb,c.arg(1));
        return errors_->get(c.memory,teb,c.arg(1));
    } catch (const MemoryFault&) { return bad_pointer; }
}

Va Automation::error_generation(Va teb) { return errors_ ? errors_->generation(teb) : 0; }

unsigned Automation::dispatch_error(Call& c,Va teb,Va before,unsigned status,Va output) {
    return errors_ ? errors_->exception(c,teb,before,status,output) : status;
}

void Automation::thread_exit(Va teb,Call* cleanup) {
    if (errors_) errors_->leave(teb,cleanup);
}

} // namespace transmute::win64
