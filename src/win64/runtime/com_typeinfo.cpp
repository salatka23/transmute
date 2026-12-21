#include "win64/runtime/automation.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Short=std::uint16_t;
using Word=std::uint32_t;
using Long=std::int32_t;
using Guid=std::array<std::uint8_t,16>;
constexpr Word invalid=0x80070057, bad_pointer=0x80004003, no_interface=0x80004002;
constexpr Word not_implemented=0x80004001, no_memory=0x8007000e;
constexpr Word bad_interface=0x80020001, no_member=0x80020003, no_parameter=0x80020004;
constexpr Word mismatch=0x80020005, unknown_name=0x80020006, bad_type=0x80020008;
constexpr Word bad_index=0x8002000b, bad_count=0x8002000e;
constexpr Short put_property=4,put_reference=8,byref=0x4000;
constexpr Guid iunknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid idispatch{0,4,2,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid itypeinfo{1,4,2,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};

// https://learn.microsoft.com/windows/win32/api/oleauto/ns-oleauto-methoddata
// Guest records are copied during creation. A caller may use stack-local
// INTERFACEDATA, method and parameter descriptions.
struct InterfaceData { Va table; Word count,padding; };
struct MethodData {
    Va name,parameters;
    Long id;
    Word index,convention,count;
    Short flags,type;
    Word padding;
};
struct ParamData { Va name; Short type,pad[3]; };
struct Parameters { Va values,named; Word count,named_count; };
static_assert(sizeof(InterfaceData)==16 && sizeof(MethodData)==40 && offsetof(MethodData,flags)==32);
static_assert(sizeof(ParamData)==16 && sizeof(Parameters)==24);

struct InvalidData {};
std::u16string read_name(Memory& m,Va address) {
    if (!address) throw InvalidData{};
    std::u16string result;
    for (unsigned i=0;i<32768;++i) {
        const auto ch=m.read<char16_t>(address+i*2);
        if (!ch) return result;
        result+=ch;
    }
    throw InvalidData{};
}

struct Param {
    std::u16string name;
    Short type;
};
struct Method {
    std::u16string name;
    std::vector<Param> parameters;
    Long id;
    Word index;
    Short flags,type;
};
struct Object {
    VirtualMemory& vm;
    Va self{},dispatch{},outer{},instance{},info{};
    Word references{1},calls{},locale{};
    std::vector<Method> methods;
    explicit Object(VirtualMemory& vm) : vm(vm) {}
    ~Object() { if (self) vm.release(self); }
};
struct Scratch {
    VirtualMemory& vm;
    Va address{};
    ~Scratch() { if (address) vm.release(address); }
};
template<class F> struct OnExit {
    F action;
    ~OnExit() { try { action(); } catch (...) { /* Preserve an earlier failure. */ } }
};

Va method(Call& c,Va self,unsigned index) {
    const auto table=c.memory.read<Va>(self);
    if (!table) throw InvalidData{};
    const auto target=c.memory.read<Va>(table+sizeof(Va)*index);
    if (!target) throw InvalidData{};
    return target;
}
Word adjust(Call& c,Va object,unsigned index) {
    return Word(c.callback(method(c,object,index),std::array{object}));
}
Word publish_reference(Call& c,Va owner,Va value,Va out) {
    adjust(c,owner,1);
    try { c.memory.write(out,value); }
    catch (...) { adjust(c,owner,2); throw; }
    return 0;
}
template<std::size_t N>
void table(Memory& memory,Va address,const std::array<Va,N>& entries) {
    memory.write(address,address+8);
    memory.write(address+8,entries);
}

} // namespace

struct Automation::TypeInfos {
    Automation& owner;
    VirtualMemory& vm;
    std::array<Va,22> type_slots{};
    std::array<Va,3> unknown_slots{};
    std::array<Va,7> dispatch_slots{};
    std::mutex mutex;
    std::map<Va,std::shared_ptr<Object>> objects;

    explicit TypeInfos(Automation& owner) : owner(owner),vm(owner.vm_) {}

    Word publish(Memory& memory,const std::shared_ptr<Object>& object,Va out) {
        std::lock_guard lock(mutex);
        objects.emplace(object->self,object);
        try {
            if (object->dispatch) objects.emplace(object->dispatch,object);
            memory.write(out,object->self);
        } catch (...) {
            objects.erase(object->self);
            if (object->dispatch) objects.erase(object->dispatch);
            throw;
        }
        return 0;
    }

    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-createdisptypeinfo
    Word create_info(Call& c) {
        const auto data=c.arg(0),out=c.arg(2);
        auto& m=c.memory;
        if (!out) return invalid;
        m.write<Va>(out,0);
        if (!data) return invalid;
        const auto input=m.read<InterfaceData>(data);
        if (!input.table || !input.count || input.count>UINT16_MAX) return invalid;
        auto object=std::make_shared<Object>(vm);
        object->locale=Word(c.arg(1));
        object->methods.reserve(input.count);
        for (Word i=0;i<input.count;++i) {
            const auto record=m.read<MethodData>(input.table+i*sizeof(MethodData));
            if (record.count>63 || (record.count && !record.parameters) || !record.flags ||
                (record.flags&~15) || record.index>UINT16_MAX/8 ||
                (record.convention!=1 && record.convention!=2 && record.convention!=4)) return invalid;
            if (record.type!=24 && record.type!=25 && !valid(record.type)) return invalid;
            Method entry{read_name(m,record.name),{},record.id,record.index,record.flags,record.type};
            if (entry.name.empty()) return invalid;
            for (Word j=0;j<record.count;++j) {
                const auto param=m.read<ParamData>(record.parameters+j*sizeof(ParamData));
                if (param.type!=12 && (!valid(param.type) || param.type<=1)) return invalid;
                entry.parameters.push_back(Param{param.name ? read_name(m,param.name) : u"",param.type});
            }
            object->methods.push_back(std::move(entry));
        }
        object->self=vm.allocate(8+sizeof(type_slots));
        if (!object->self) return no_memory;
        table(m,object->self,type_slots);
        return publish(m,object,out);
    }

    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-createstddispatch
    // The returned private IUnknown owns the type information. The public
    // IDispatch delegates its identity and reference count to the outer.
    Word create_dispatch(Call& c) {
        const auto outer=c.arg(0),instance=c.arg(1),info=c.arg(2),out=c.arg(3);
        auto& m=c.memory;
        if (!out) return invalid;
        m.write<Va>(out,0);
        if (!outer || !instance || !info) return invalid;
        auto object=std::make_shared<Object>(vm);
        object->self=vm.allocate(16+sizeof(unknown_slots)+sizeof(dispatch_slots));
        if (!object->self) return no_memory;
        object->dispatch=object->self+8+sizeof(unknown_slots);
        object->outer=outer;
        object->instance=instance;
        object->info=info;
        table(m,object->self,unknown_slots);
        table(m,object->dispatch,dispatch_slots);
        adjust(c,info,1);
        try { return publish(m,object,out); }
        catch (...) { adjust(c,info,2); throw; }
    }

    Word identity(Call& c,Object& object,unsigned slot) {
        if (slot==0) {
            const auto iid=c.arg(1),out=c.arg(2);
            if (!out) return bad_pointer;
            c.memory.write<Va>(out,0);
            if (!iid) return invalid;
            const auto id=c.memory.read<Guid>(iid);
            if (object.dispatch && id==idispatch) return publish_reference(c,object.outer,object.dispatch,out);
            if (id!=iunknown && (object.dispatch || id!=itypeinfo)) return no_interface;
            std::lock_guard lock(mutex);
            if (!object.references) return no_interface;
            c.memory.write(out,object.self);
            ++object.references;
            return 0;
        }
        std::lock_guard lock(mutex);
        if (!object.references) return 0;
        if (slot==1) return ++object.references;
        if (!--object.references) {
            objects.erase(object.self);
            if (object.dispatch) objects.erase(object.dispatch);
        }
        return object.references;
    }

    Word dispatch(Call& c,Object& object,unsigned slot) {
        auto& m=c.memory;
        if (!slot) return Word(c.callback(method(c,object.outer,0),std::array{object.outer,c.arg(1),c.arg(2)}));
        if (slot<3) return adjust(c,object.outer,slot);
        if (slot==3) {
            if (!c.arg(1)) return bad_pointer;
            m.write<Word>(c.arg(1),1);
            return 0;
        }
        if (slot==4) {
            const auto out=c.arg(3);
            if (!out) return bad_pointer;
            m.write<Va>(out,0);
            if (Word(c.arg(1))) return bad_index;
            return publish_reference(c,object.info,object.info,out);
        }
        if (slot==5) {
            if (!c.arg(1) || m.read<Guid>(c.arg(1))!=Guid{}) return bad_interface;
            const std::array args{object.info,c.arg(2),c.arg(3),c.arg(5)};
            return Word(c.callback(method(c,object.info,10),args));
        }
        if (slot==6) {
            if (!c.arg(2) || m.read<Guid>(c.arg(2))!=Guid{}) return bad_interface;
            const std::array args{object.info,object.instance,c.arg(1),c.arg(4),c.arg(5),c.arg(6),c.arg(7),c.arg(8)};
            return Word(c.callback(method(c,object.info,11),args));
        }
        return invalid;
    }

    Word ids(Call& c,const Object& object) {
        const auto names=c.arg(1),out=c.arg(3);
        const auto count=Word(c.arg(2));
        if (!names || !out || !count || count>UINT16_MAX) return invalid;
        auto& m=c.memory;
        std::vector<Long> answers(count,-1);
        const auto key=fold_case(read_name(m,m.read<Va>(names)));
        const auto it=std::ranges::find_if(object.methods,[&](const Method& item) { return fold_case(item.name)==key; });
        if (it!=object.methods.end()) {
            answers[0]=it->id;
            for (Word i=1;i<count;++i) {
                const auto name=fold_case(read_name(m,m.read<Va>(names+i*8)));
                for (Word j=0;j<it->parameters.size();++j)
                    if (fold_case(it->parameters[j].name)==name) { answers[i]=Long(j); break; }
            }
        }
        m.write(out,answers.data(),answers.size()*sizeof(Long));
        return std::ranges::find(answers,-1)==answers.end() ? 0u : unknown_name;
    }

    Word names(Call& c,const Object& object) {
        const auto out=c.arg(2),count=c.arg(4);
        const auto limit=Word(c.arg(3));
        if (!out || !count) return invalid;
        auto& m=c.memory;
        m.write<Word>(count,0);
        const auto it=std::ranges::find(object.methods,Long(c.arg(1)),&Method::id);
        if (it==object.methods.end()) return no_member;
        const auto n=std::min<Word>(limit,Word(it->parameters.size()+1));
        std::vector<Va> strings(n);
        OnExit cleanup{[&] { for (const auto p : strings) if (p) owner.free_string(m,p); }};
        for (Word i=0;i<n;++i) {
            const auto& text=i ? it->parameters[i-1].name : it->name;
            strings[i]=owner.alloc_string(m,0,text.size()*2);
            if (!strings[i]) return no_memory;
            m.write(strings[i],text.data(),text.size()*2);
        }
        if (n) m.write(out,strings.data(),sizeof(Va)*n);
        m.write(count,n);
        strings.clear();
        return 0;
    }

    // Named slots lead DISPPARAMS; the remaining positional values are in
    // reverse order. Errors report the physical argument index, including
    // when a parameter was passed by name.
    Word invoke(Call& c,const Object& object,Va teb) {
        const auto instance=c.arg(1),params=c.arg(4),out=c.arg(5),error=c.arg(7);
        const auto id=Long(c.arg(2));
        const auto flags=Short(c.arg(3));
        if (!instance || !params || !flags || (flags&~15)) return invalid;
        auto& m=c.memory;
        const auto it=std::ranges::find_if(object.methods,[&](const Method& item) {
            return item.id==id && (item.flags&flags);
        });
        if (it==object.methods.end()) return no_member;
        const auto& entry=*it;
        const auto args=m.read<Parameters>(params);
        if (args.count!=entry.parameters.size()) return bad_count;
        if (args.named_count>args.count || (args.count && !args.values) ||
            (args.named_count && !args.named)) return invalid;
        auto fail=[&](Word index,Word hr) {
            if (error) m.write(error,index);
            return hr;
        };
        std::vector<Word> indices(args.count,UINT32_MAX);
        const bool property=entry.flags&(put_property|put_reference);
        bool assigned=false;
        for (Word i=0;i<args.named_count;++i) {
            const auto key=m.read<Long>(args.named+i*sizeof(Long));
            const bool last=property && key==-3; // DISPID_PROPERTYPUT
            const auto position=last ? args.count-1 : Word(key);
            if (position>=args.count || indices[position]!=UINT32_MAX) return fail(i,no_parameter);
            indices[position]=i;
            assigned|=last;
        }
        if (property && !assigned) return no_parameter;
        Word next=args.count;
        for (auto& index : indices) if (index==UINT32_MAX) index=--next;
        if (entry.type==14 || (entry.type&byref)) return bad_type;
        CallbackFp layout;
        if (entry.type==4 || entry.type==5) layout.result_bytes=width(entry.type);
        std::vector<Va> words(args.count+1);
        words[0]=instance;
        std::vector<Value> temporaries(args.count);
        Scratch indirect{vm};
        OnExit cleanup{[&] {
            for (const auto& value : temporaries)
                try { owner.release(c,value); } catch (...) { /* Drop remaining temporary values. */ }
        }};
        for (Word i=0;i<args.count;++i) {
            const auto index=indices[i];
            const auto at=args.values+index*sizeof(Value);
            const auto actual=m.read<Value>(at);
            const auto formal=entry.parameters[i].type;
            auto& word=words[i+1];
            if (formal&byref) {
                if (formal==actual.type) word=actual.payload;
                else if (formal==(byref|12)) word=at;
                if (!word) return fail(index,mismatch);
                continue;
            }
            if (formal==14) return fail(index,bad_type);
            // The implicit instance pointer occupies the first register.
            if (i+1<layout.slot_bytes.size() && (formal==4 || formal==5))
                layout.slot_bytes[i+1]=width(formal);
            Value converted{};
            if (formal==12) {
                converted=actual;
                if (const auto hr=owner.duplicate(c,converted)) return fail(index,hr);
            } else if (const auto hr=owner.convert(c,actual,formal,0,object.locale,converted))
                return fail(index,hr);
            temporaries[i]=converted;
            if (formal==12) {
                // A by-value Win64 VARIANT is passed indirectly through an
                // aligned temporary, including when its slot is on the stack.
                if (!indirect.address) indirect.address=vm.allocate(32*args.count,true);
                if (!indirect.address) return no_memory;
                word=indirect.address+32*i;
                m.write(word,converted);
            } else word=converted.payload;
        }
        const auto before=entry.type==25 ? owner.error_generation(teb) : 0;
        const auto result=c.callback_fp(method(c,instance,entry.index),words,layout);
        if (entry.type==25) return owner.dispatch_error(c,teb,before,Word(result),c.arg(6)); // VT_HRESULT
        Value answer{};
        if (entry.type!=24 && entry.type) {
            answer.type=entry.type;
            auto size=width(entry.type);
            if (entry.type&0x2000) size=8;
            answer.payload=size==8 ? result : result&((Va{1}<<(8*size))-1);
        }
        if (out && !property) return owner.commit(c,out,answer,12,false);
        return owner.release(c,answer);
    }

    Va call(std::string_view name,Call& c,Va teb) {
        if (name=="CreateDispTypeInfo") return create_info(c);
        if (name=="CreateStdDispatch") return create_dispatch(c);
        const auto self=c.arg(0);
        std::shared_ptr<Object> object;
        {
            std::lock_guard lock(mutex);
            const auto it=objects.find(self);
            if (it==objects.end()) return invalid;
            object=it->second;
            ++object->calls;
        }
        // A reentrant Release can retire the inner unknown during Invoke.
        // Delay the external ITypeInfo::Release until the last caller leaves.
        OnExit unpin{[&] {
            Va info{};
            {
                std::lock_guard lock(mutex);
                if (!--object->calls && !object->references) info=std::exchange(object->info,0);
            }
            if (info) adjust(c,info,2);
        }};
        const std::string_view prefix=!object->dispatch ? "AUTO.Type." :
                                      object->dispatch==self ? "AUTO.Dispatch." : "AUTO.Unknown.";
        if (!name.starts_with(prefix)) return invalid;
        name.remove_prefix(prefix.size());
        unsigned slot{};
        const auto parsed=std::from_chars(name.data(),name.data()+name.size(),slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=name.data()+name.size()) return invalid;
        if (self==object->dispatch) return dispatch(c,*object,slot);
        if (slot<3) return identity(c,*object,slot);
        if (object->dispatch) return invalid;
        switch (slot) {
        case 7: return names(c,*object);
        case 10: return ids(c,*object);
        case 11: return invoke(c,*object,teb);
        default: return not_implemented;
        }
    }
};

void Automation::bind(const RegisterService& service) {
    bind_errors(service);
    bind_typelibs(service);
    auto types=std::make_shared<TypeInfos>(*this);
    auto bind_table=[&](const char* prefix,auto& slots) {
        for (Word slot=0;slot<slots.size();++slot)
            slots[slot]=service(std::string(prefix)+std::to_string(slot));
    };
    bind_table("AUTO.Unknown.",types->unknown_slots);
    bind_table("AUTO.Dispatch.",types->dispatch_slots);
    bind_table("AUTO.Type.",types->type_slots);
    types_=std::move(types);
}

Va Automation::type_api(std::string_view name,Call& c,Va teb) {
    if (!types_) return no_interface;
    try { return types_->call(name,c,teb); }
    catch (const InvalidData&) { return invalid; }
    catch (const MemoryFault&) { return bad_pointer; }
}

} // namespace transmute::win64
