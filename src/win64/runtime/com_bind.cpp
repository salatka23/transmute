// Bind contexts and the running object table from the Microsoft Learn
// reference (IBindCtx, IRunningObjectTable, CreateBindCtx and
// GetRunningObjectTable). Both are native objects whose methods run here.
// Monikers in the table are compared by their comparison data (IROTData), or
// by class and display name when they have none.
#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <vector>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
using Guid=std::array<std::uint8_t,16>;
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid bind_ctx{0x0e,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid running_table{0x10,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid rot_data{0xc0,0x6b,0x9f,0xf2,0x21,0x50,0xce,0x11,0xaa,0x15,0,0,0x69,0x01,0x29,0x3f};
constexpr Guid external_connection{0x19,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr std::string_view context_prefix="COM.Bind.C", table_prefix="COM.Bind.R";
constexpr Word ok=0,invalid=0x80070057,bad_pointer=0x80004003,no_interface=0x80004002,fail=0x80004005,
               not_implemented=0x80004001,no_memory=0x8007000e;
constexpr Word not_bound=0x800401e8,unavailable=0x800401e3,already_registered=0x000401e7;
constexpr std::size_t options_size=48; // BIND_OPTS3

Word call(Call& c,Va self,unsigned slot,std::vector<Va> args) {
    const auto table=c.memory.read<Va>(self);
    args.insert(args.begin(),self);
    return Word(c.callback(c.memory.read<Va>(table+8*slot),args));
}
bool bad(Word hr) { return hr>>31; }
void add_ref(Call& c,Va object) { if (object) call(c,object,1,{}); }
void release(Call& c,Va object) { if (object) call(c,object,2,{}); }

struct Context {
    Va self{};
    Word refs{1};
    std::array<std::uint8_t,options_size> options{};
    std::vector<Va> bound;
    std::vector<std::pair<std::u16string,Va>> params;
};
struct Entry {
    Word cookie{};
    Va object{},moniker{},external{};
    std::vector<std::uint8_t> key{};
    std::uint64_t changed{};
    bool has_time{};
};
struct Scratch {
    VirtualMemory& vm;
    Va address;
    ~Scratch() { if (address) vm.release(address); }
};
} // namespace

struct Com::Binding {
    std::mutex mutex;
    std::array<Va,13> context_slots{};
    std::array<Va,10> table_slots{};
    Va walk{},create_context{};
    std::map<Va,std::shared_ptr<Context>> contexts;
    Va table{};
    std::vector<Entry> entries;
    Word next_cookie{1};
};

void Com::bind_monikers(const RegisterService& service) {
    binding_=std::make_shared<Binding>();
    for (unsigned i=0;i<binding_->context_slots.size();++i)
        binding_->context_slots[i]=service(std::string(context_prefix)+std::to_string(i));
    for (unsigned i=0;i<binding_->table_slots.size();++i)
        binding_->table_slots[i]=service(std::string(table_prefix)+std::to_string(i));
    binding_->walk=service("COM.Moniker.Walk");
    binding_->create_context=service("CreateBindCtx");
}

std::optional<Va> Com::binding_call(std::string_view name,Call& c) {
    if (!binding_) return not_implemented;
    auto& b=*binding_;
    auto& m=c.memory;
    // The table is a process-wide object that is never destroyed.
    auto table=[&]() -> Va {
        std::lock_guard lock(b.mutex);
        if (!b.table) {
            const auto address=vm_.allocate(8+sizeof(b.table_slots));
            if (!address) return 0;
            m.write(address,address+8);
            m.write(address+8,b.table_slots);
            b.table=address;
        }
        return b.table;
    };
    // What a moniker is after IMoniker::Reduce, as bytes that are equal for
    // equal monikers. `time`, when asked for, is where its last change goes.
    auto key_of=[&](Va moniker,std::vector<std::uint8_t>& key,std::uint64_t* time) -> Word {
        constexpr std::size_t room=4096;
        Scratch block{vm_,vm_.allocate(room+64,true)};
        if (!block.address) return no_memory;
        const auto cell=block.address,id=cell+16,buffer=cell+64;
        if (const auto hr=Word(c.callback(b.create_context,std::array<Va,2>{0,cell})); bad(hr)) return hr;
        const auto context=m.read<Va>(cell);
        m.write<Va>(cell,0);
        Word hr=call(c,moniker,10,{context,0,0,cell}); // Reduce, as far as possible
        const auto smaller=bad(hr) ? 0 : m.read<Va>(cell),reduced=smaller ? smaller : moniker;
        if (time) {
            m.write<Va>(cell,0);
            *time=bad(call(c,reduced,16,{context,0,cell})) ? 0 : m.read<std::uint64_t>(cell);
        }
        m.write(id,rot_data);
        m.write<Va>(cell,0);
        hr=call(c,reduced,0,{id,cell});
        if (!bad(hr)) {
            const auto data=m.read<Va>(cell);
            hr=call(c,data,3,{buffer,room,cell});
            if (!bad(hr)) {
                key.resize(std::min<std::size_t>(m.read<Word>(cell),room));
                m.read(buffer,key.data(),key.size());
            }
            release(c,data);
        } else {
            m.write<Va>(cell,0);
            hr=call(c,reduced,20,{context,0,cell}); // GetDisplayName
            if (!bad(hr)) {
                const auto text=m.read<Va>(cell);
                auto name=c.wide(text);
                Call nested(m,std::array{text});
                dispatch("CoTaskMemFree",nested,{},0);
                for (auto& ch : name) if (ch>=u'a' && ch<=u'z') ch-=32;
                hr=call(c,reduced,3,{id}); // GetClassID
                key.resize(16+2*name.size());
                m.read(id,key.data(),16);
                std::memcpy(key.data()+16,name.data(),2*name.size());
            }
        }
        release(c,smaller);
        release(c,context);
        return hr;
    };
    // The entry registered first for an equal moniker, if any.
    auto same=[&](const std::vector<std::uint8_t>& key) -> std::optional<Entry> {
        std::lock_guard lock(b.mutex);
        const auto it=std::ranges::find(b.entries,key,&Entry::key);
        return it==b.entries.end() ? std::nullopt : std::optional(*it);
    };
    auto find=[&](Va moniker) -> std::optional<Entry> {
        std::vector<std::uint8_t> key;
        return bad(key_of(moniker,key,nullptr)) ? std::nullopt : same(key);
    };
    if (name=="GetRunningObjectTable" || name=="CreateBindCtx") {
        // GetRunningObjectTable(reserved, table*); CreateBindCtx(reserved, context*)
        if (!c.arg(1)) return invalid;
        m.write<Va>(c.arg(1),0);
        if (c.arg(0)) return invalid;
        if (name=="GetRunningObjectTable") {
            const auto object=table();
            if (!object) return no_memory;
            m.write<Va>(c.arg(1),object);
            return ok;
        }
        auto context=std::make_shared<Context>();
        // BIND_OPTS3 defaults: STGM_READWRITE, CLSCTX_SERVER and the
        // user default locale.
        const Word defaults[]{Word(options_size),0,2,0,0,0x15,0x400};
        std::memcpy(context->options.data(),defaults,sizeof(defaults));
        const auto address=context->self=vm_.allocate(8+sizeof(b.context_slots));
        if (!address) return no_memory;
        m.write(address,address+8);
        m.write(address+8,b.context_slots);
        {
            std::lock_guard lock(b.mutex);
            b.contexts.emplace(address,context);
        }
        m.write<Va>(c.arg(1),address);
        return ok;
    }
    const bool is_table=name.starts_with(table_prefix);
    auto rest=name.substr(context_prefix.size());
    unsigned slot{};
    const auto parsed=std::from_chars(rest.data(),rest.data()+rest.size(),slot);
    if (parsed.ec!=std::errc{} || parsed.ptr!=rest.data()+rest.size()) return invalid;

    if (is_table) {
        // https://learn.microsoft.com/windows/win32/api/objidl/nn-objidl-irunningobjecttable
        switch (slot) {
        case 0: {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            const auto iid=m.read<Guid>(c.arg(1));
            if (iid!=unknown && iid!=running_table) return no_interface;
            m.write<Va>(c.arg(2),c.arg(0));
            return ok;
        }
        case 1: case 2: return 1;
        case 3: { // Register(flags, object, moniker, cookie*)
            if (!c.arg(2) || !c.arg(3) || !c.arg(4)) return invalid;
            if (Word(c.arg(1)) & ~3u) return invalid;
            Entry entry{0,c.arg(2),c.arg(3)};
            if (const auto hr=key_of(entry.moniker,entry.key,&entry.changed); bad(hr)) return hr;
            entry.has_time=entry.changed!=0;
            const bool duplicate=same(entry.key).has_value();
            add_ref(c,entry.object);
            add_ref(c,entry.moniker);
            // A strong registration is an external connection of the object.
            if (c.arg(1) & 1) {
                Scratch block{vm_,vm_.allocate(32,true)};
                if (block.address) {
                    m.write(block.address,external_connection);
                    if (!bad(call(c,entry.object,0,{block.address,block.address+16}))) entry.external=m.read<Va>(block.address+16);
                    if (entry.external) call(c,entry.external,3,{1,0}); // AddConnection(EXTCONN_STRONG)
                }
            }
            Word cookie;
            {
                std::lock_guard lock(b.mutex);
                cookie=entry.cookie=b.next_cookie++;
                b.entries.push_back(entry);
            }
            m.write<Word>(c.arg(4),cookie);
            return duplicate ? already_registered : ok;
        }
        case 4: { // Revoke(cookie)
            Entry removed;
            {
                std::lock_guard lock(b.mutex);
                const auto it=std::ranges::find_if(b.entries,[&](const Entry& e) { return e.cookie==Word(c.arg(1)); });
                if (it==b.entries.end()) return invalid;
                removed=*it;
                b.entries.erase(it);
            }
            if (removed.external) call(c,removed.external,4,{1,0,1}); // ReleaseConnection
            release(c,removed.external);
            release(c,removed.object);
            release(c,removed.moniker);
            return ok;
        }
        case 5: // IsRunning(moniker)
            if (!c.arg(1)) return invalid;
            return find(c.arg(1)) ? ok : 1u;
        case 6: { // GetObject(moniker, object*)
            if (!c.arg(2)) return invalid;
            m.write<Va>(c.arg(2),0);
            if (!c.arg(1)) return invalid;
            const auto entry=find(c.arg(1));
            if (!entry) return unavailable;
            add_ref(c,entry->object);
            m.write<Va>(c.arg(2),entry->object);
            return ok;
        }
        case 7: { // NoteChangeTime(cookie, FILETIME*)
            if (!c.arg(2)) return invalid;
            const auto time=m.read<std::uint64_t>(c.arg(2));
            std::lock_guard lock(b.mutex);
            const auto it=std::ranges::find_if(b.entries,[&](const Entry& e) { return e.cookie==Word(c.arg(1)); });
            if (it==b.entries.end()) return invalid;
            it->changed=time;
            it->has_time=true;
            return ok;
        }
        case 8: { // GetTimeOfLastChange(moniker, FILETIME*)
            if (!c.arg(1) || !c.arg(2)) return invalid;
            const auto entry=find(c.arg(1));
            if (!entry || !entry->has_time) return unavailable;
            m.write<std::uint64_t>(c.arg(2),entry->changed);
            return ok;
        }
        case 9: { // EnumRunning(enumerator*)
            if (!c.arg(1)) return invalid;
            m.write<Va>(c.arg(1),0);
            std::vector<Va> list;
            {
                std::lock_guard lock(b.mutex);
                for (const auto& entry : b.entries) list.push_back(entry.moniker);
            }
            Scratch block{vm_,vm_.allocate(8*list.size()+8,true)};
            if (!block.address) return no_memory;
            if (!list.empty()) m.write(block.address,list.data(),8*list.size());
            return Word(c.callback(b.walk,std::array<Va,3>{block.address,list.size(),c.arg(1)}));
        }
        default: return invalid;
        }
    }

    // https://learn.microsoft.com/windows/win32/api/objidl/nn-objidl-ibindctx
    std::shared_ptr<Context> context;
    {
        std::lock_guard lock(b.mutex);
        const auto it=b.contexts.find(c.arg(0));
        if (it==b.contexts.end()) return invalid;
        context=it->second;
    }
    auto key=[&](Va text) { return c.wide(text); };
    switch (slot) {
    case 0: {
        if (!c.arg(2)) return bad_pointer;
        m.write<Va>(c.arg(2),0);
        const auto iid=m.read<Guid>(c.arg(1));
        if (iid!=unknown && iid!=bind_ctx) return no_interface;
        std::lock_guard lock(b.mutex);
        ++context->refs;
        m.write<Va>(c.arg(2),context->self);
        return ok;
    }
    case 1: {
        std::lock_guard lock(b.mutex);
        return ++context->refs;
    }
    case 2: {
        std::vector<Va> held;
        Word refs;
        {
            std::lock_guard lock(b.mutex);
            refs=--context->refs;
            if (!refs) {
                held=context->bound;
                for (const auto& param : context->params) held.push_back(param.second);
                b.contexts.erase(context->self);
            }
        }
        for (const auto object : held) release(c,object);
        if (!refs) vm_.release(context->self);
        return refs;
    }
    case 3: { // RegisterObjectBound(object)
        if (!c.arg(1)) return invalid;
        add_ref(c,c.arg(1));
        std::lock_guard lock(b.mutex);
        context->bound.push_back(c.arg(1));
        return ok;
    }
    case 4: { // RevokeObjectBound(object)
        if (!c.arg(1)) return invalid;
        {
            std::lock_guard lock(b.mutex);
            const auto it=std::ranges::find(context->bound,c.arg(1));
            if (it==context->bound.end()) return not_bound;
            context->bound.erase(it);
        }
        release(c,c.arg(1));
        return ok;
    }
    case 5: { // ReleaseBoundObjects
        std::vector<Va> held;
        {
            std::lock_guard lock(b.mutex);
            held.swap(context->bound);
        }
        for (const auto object : held) release(c,object);
        return ok;
    }
    case 6: { // SetBindOptions(BIND_OPTS*)
        if (!c.arg(1)) return invalid;
        const auto size=m.read<Word>(c.arg(1));
        if (size<16) return invalid;
        std::array<std::uint8_t,options_size> copy{};
        m.read(c.arg(1),copy.data(),std::min<std::size_t>(size,options_size));
        std::lock_guard lock(b.mutex);
        std::copy_n(copy.begin()+4,std::min<std::size_t>(size,options_size)-4,context->options.begin()+4);
        return ok;
    }
    case 7: { // GetBindOptions(BIND_OPTS*)
        if (!c.arg(1)) return invalid;
        const auto size=m.read<Word>(c.arg(1));
        if (size<16) return invalid;
        std::array<std::uint8_t,options_size> copy;
        {
            std::lock_guard lock(b.mutex);
            copy=context->options;
        }
        const auto count=std::min<std::size_t>(size,options_size);
        m.write(c.arg(1)+4,copy.data()+4,count-4);
        return ok;
    }
    case 8: { // GetRunningObjectTable(table*)
        if (!c.arg(1)) return invalid;
        const auto object=table();
        m.write<Va>(c.arg(1),object);
        return object ? ok : no_memory;
    }
    case 9: { // RegisterObjectParam(key, object)
        if (!c.arg(1) || !c.arg(2)) return invalid;
        const auto name_key=key(c.arg(1));
        add_ref(c,c.arg(2));
        Va previous=0;
        {
            std::lock_guard lock(b.mutex);
            auto it=std::ranges::find_if(context->params,[&](const auto& p) { return p.first==name_key; });
            if (it!=context->params.end()) { previous=it->second; it->second=c.arg(2); }
            else context->params.emplace_back(name_key,c.arg(2));
        }
        release(c,previous);
        return ok;
    }
    case 10: { // GetObjectParam(key, object*)
        if (!c.arg(2)) return invalid;
        m.write<Va>(c.arg(2),0);
        if (!c.arg(1)) return invalid;
        const auto name_key=key(c.arg(1));
        Va object=0;
        {
            std::lock_guard lock(b.mutex);
            auto it=std::ranges::find_if(context->params,[&](const auto& p) { return p.first==name_key; });
            if (it==context->params.end()) return fail;
            object=it->second;
        }
        add_ref(c,object);
        m.write<Va>(c.arg(2),object);
        return ok;
    }
    case 11: // EnumObjectParam
        if (c.arg(1)) m.write<Va>(c.arg(1),0);
        return not_implemented;
    case 12: { // RevokeObjectParam(key)
        if (!c.arg(1)) return invalid;
        const auto name_key=key(c.arg(1));
        Va object=0;
        {
            std::lock_guard lock(b.mutex);
            auto it=std::ranges::find_if(context->params,[&](const auto& p) { return p.first==name_key; });
            if (it==context->params.end()) return fail;
            object=it->second;
            context->params.erase(it);
        }
        release(c,object);
        return ok;
    }
    default: return invalid;
    }
}

} // namespace transmute::win64
