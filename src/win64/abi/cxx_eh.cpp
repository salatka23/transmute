#include "win64/abi/cxx_eh.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace transmute::win64::cxx {
namespace {

using Word=std::uint32_t;
using Signed=std::int32_t;
constexpr Word exception_code=0xe06d7363;
constexpr Word magic=0x19930520;
constexpr unsigned max_entries=65536;

[[noreturn]] void malformed(const char* detail) {
    throw std::runtime_error(std::string("invalid Win64 C++ exception metadata: ")+detail);
}

// FH3 records in an AMD64 PE use 32-bit image-relative offsets, including
// the names, catch tables and funclets. A thrown type can belong to a
// different image from the code that handles it.
struct Image {
    Memory& memory;
    SehModule module;
    Image(Memory& memory,const SehCallbacks& hooks,Va pc) : memory(memory) {
        auto image=hooks.lookup(pc);
        if (!image || pc<image->base || pc-image->base>=image->size) malformed("image");
        module=*image;
    }
    Va at(Word rva,Va size) const {
        if (!rva || rva>=module.size || size>module.size-rva) malformed("image range");
        return module.base+rva;
    }
    Va code(Word rva) const {
        auto address=at(rva,1);
        if (!(memory.rights(address)&Execute)) malformed("funclet address");
        return address;
    }
    template<typename T>
    T read(Word rva) const { return memory.read<T>(at(rva,sizeof(T))); }

    template<typename T>
    std::vector<T> array(Word rva,Word count) const {
        if (!count) return {};
        if (count>max_entries) malformed("table size");
        const auto address=at(rva,Va(count)*sizeof(T));
        std::vector<T> result(count);
        memory.read(address,result.data(),result.size()*sizeof(T));
        return result;
    }

    std::string type(Word rva) const {
        const auto ptr=at(rva,17)+16;
        const auto limit=std::min<Word>(module.size-rva-16,65536);
        std::string name;
        for (Word i=0;i<limit;++i) {
            const auto ch=memory.read<char>(ptr+i);
            if (!ch) {
                if (name.empty()) malformed("empty type name");
                return name;
            }
            name.push_back(ch);
        }
        malformed("unterminated type name");
    }
};

struct ThrowInfo {
    Word qualifiers, destroy, forward, types;
};
struct Type {
    Word properties, name;
    Signed offset, vbptr, vbslot;
    Word bytes, copy;
};
struct FrameInfo {
    Word signature, states, actions, blocks, tries, ip_count, ip_map;
    Signed help;
    Word specification, flags;
};
struct State { Word ip; Signed state; };
struct Action { Signed next; Word proc; };
struct Block { Signed low, high, last_catch; Word count, handlers; };
struct Handler { Word flags, name; Signed slot; Word proc; Signed parent; };
static_assert(sizeof(Type)==28 && sizeof(FrameInfo)==40 && sizeof(Handler)==20 && sizeof(Block)==20);

struct Catch {
    Handler handler;
    Type type;
};

struct Thrown {
    Image image;
    ThrowInfo info;
    Va object;
    std::vector<Word> types;

    Thrown(Memory& memory,const SehCallbacks& hooks,const SehException& record)
        : image(memory,hooks,record.arguments.at(2)),object(record.arguments.at(1)) {
        const auto address=record.arguments.at(2);
        if (record.arguments.at(3)!=image.module.base || !object) malformed("throw image or object");
        info=image.read<ThrowInfo>(static_cast<Word>(address-image.module.base));
        const auto count=image.read<Word>(info.types);
        if (!count || info.types>UINT32_MAX-4) malformed("catchable types");
        types=image.array<Word>(info.types+4,count);
    }

    std::optional<Type> match(const Image& owner,const Handler& handler) const {
        if (!handler.name) return Type{}; // catch (...)
        const auto wanted=owner.type(handler.name);
        for (auto rva : types) {
            const auto type=image.read<Type>(rva);
            if (image.type(type.name)!=wanted) continue;
            if ((type.properties&2) && !(handler.flags&8)) continue; // reference only
            if (info.qualifiers & ~handler.flags & 3) continue;
            return type;
        }
        return {};
    }

    Va adjusted(Va ptr,const Type& type) const {
        if (!ptr) return 0;
        auto base=ptr;
        if (type.vbptr>=0) {
            const Va p=ptr+type.vbptr;
            const Va table=image.memory.read<Va>(p);
            base=p+image.memory.read<Signed>(table+type.vbslot);
        }
        return base+type.offset;
    }

    void bind(GuestThread& t,const Catch& selected,Va frame) const {
        const auto& handler=selected.handler;
        const auto& type=selected.type;
        if (!handler.name || !handler.slot) return;
        const auto dest=frame+handler.slot;
        const auto size=handler.flags&8 ? sizeof(Va) : type.bytes;
        const auto low=t.memory.read<Va>(t.cpu.gs_base+16);
        const auto high=t.memory.read<Va>(t.cpu.gs_base+8);
        if (!size || size>(1u<<24) || dest<low || dest>=high || size>high-dest) malformed("catch variable");
        t.memory.check_write(dest,size);
        if (handler.flags&8) {
            t.memory.write(dest,adjusted(object,type));
        } else if (type.properties&1) {
            if (size==8 && (type.offset || type.vbptr>=0)) {
                t.memory.write(dest,adjusted(t.memory.read<Va>(object),type));
                return;
            }
            std::vector<std::byte> bytes(size);
            t.memory.read(object,bytes.data(),size);
            t.memory.write(dest,bytes.data(),size);
        } else {
            const auto source=adjusted(object,type);
            if (type.copy) {
                const auto fn=image.code(type.copy);
                if (type.properties&4) t.call(fn,std::array<Va,3>{dest,source,1});
                else t.call(fn,std::array<Va,2>{dest,source});
            } else {
                std::vector<std::byte> bytes(size);
                t.memory.read(source,bytes.data(),size);
                t.memory.write(dest,bytes.data(),size);
            }
        }
    }
};

struct Frame {
    Image image;
    FrameInfo info;
    std::vector<State> states;
    std::vector<Block> tries;
    Signed state;

    Frame(Memory& memory,const SehCallbacks& hooks,Va pc,Va base,Va data)
        : image(memory,hooks,pc) {
        if (base!=image.module.base || data<base || data-base>=image.module.size) malformed("function data");
        const auto pointer=image.read<Word>(static_cast<Word>(data-base));
        info=image.read<FrameInfo>(pointer);
        if ((info.signature&0x1fffffff)!=(magic+2)) malformed("unsupported frame version");
        if (info.states>max_entries) malformed("unwind state count");
        states=image.array<State>(info.ip_map,info.ip_count);
        Word previous{};
        for (const auto& entry : states) {
            if (entry.ip<previous || entry.ip>=image.module.size || entry.state< -1 ||
                entry.state>=static_cast<Signed>(info.states)) malformed("IP to state map");
            previous=entry.ip;
        }
        tries=image.array<Block>(info.tries,info.blocks);
        for (const auto& b : tries)
            if (b.low<0 || b.high<b.low || b.last_catch<b.high ||
                b.last_catch>=static_cast<Signed>(info.states) || !b.count) malformed("try range");
        state=state_at(pc);
    }

    Signed state_at(Va pc) const {
        Signed value=-1;
        if (pc<image.module.base || pc-image.module.base>=image.module.size) return value;
        for (const auto& s : states) {
            if (s.ip>pc-image.module.base) break;
            value=s.state;
        }
        return value;
    }

    std::optional<Catch> select(const Thrown& object) const {
        for (const auto& b : tries) {
            if (state<b.low || state>b.high) continue;
            for (const auto& h : image.array<Handler>(b.handlers,b.count))
                if (auto match=object.match(image,h)) return Catch{h,*match};
        }
        return {};
    }

    Signed target_state(Va target) const {
        for (const auto& b : tries) {
            if (state<b.low || state>b.high) continue;
            for (const auto& h : image.array<Handler>(b.handlers,b.count))
                if (image.module.base+h.proc==target) return b.low-1;
        }
        return state_at(target);
    }

    void cleanup(GuestThread& t,Va frame,bool last,Va target) const {
        if (state<0) return;
        const auto stop=last ? target_state(target) : -1;
        const auto actions=image.array<Action>(info.actions,info.states);
        std::vector<Va> pending;
        for (auto i=state;i>stop;) {
            const auto a=actions.at(i);
            if (a.next< -1 || a.next>=i) malformed("unwind transition");
            if (a.proc) pending.push_back(image.code(a.proc));
            i=a.next;
        }
        for (auto fn : pending) t.call(fn,std::array<Va,2>{0,frame});
    }
};

} // namespace

SehException make_exception(GuestThread& t,Call& c,const SehCallbacks& hooks) {
    const auto object=c.arg(0), metadata=c.arg(1);
    if (!object && !metadata) throw std::runtime_error("C++ rethrow outside a supported catch");
    const auto source=Image(t.memory,hooks,metadata);
    return {exception_code,1,0,{magic,object,metadata,source.module.base}};
}

Va frame_handler(GuestThread& t,Call& c,const SehCallbacks& hooks) {
    const auto record=read_exception_record(t.memory,c.arg(0));
    const auto stack=c.arg(1);
    const auto dispatch=t.memory.read<std::array<Va,10>>(c.arg(3));
    const auto target=dispatch[4];
    const Frame frame(t.memory,hooks,dispatch[0],dispatch[1],dispatch[7]);
    if (record.flags&2) {
        frame.cleanup(t,stack,record.flags&0x20,target);
        return 1; // ExceptionContinueSearch
    }
    if (record.code!=exception_code || record.arguments.size()!=4 || record.arguments[0]!=magic)
        return 1;
    const Thrown exception(t.memory,hooks,record);
    const auto selected=frame.select(exception);
    if (!selected) return 1;
    if (!t.exception_origin || t.exception_depth>=12) malformed("no active exception frame");
    const auto proc=frame.image.code(selected->handler.proc);

    // Stay below the throw site while constructing the catch variable,
    // invoking destruction funclets and running the catch. Its return value
    // names the continuation in the original function, not a C++ result.
    auto next=*t.exception_origin;
    const auto scratch=t.cpu.gs_base+0x4000+page_size*t.exception_depth++;
    struct Restore { unsigned& depth; ~Restore() { --depth; } } restore{t.exception_depth};
    exception.bind(t,*selected,stack);
    unwind_seh(next,t.memory,record,hooks,scratch,stack,proc,0);
    const auto resume=t.call(proc,std::array<Va,2>{0,stack});
    if (exception.info.destroy)
        t.call(exception.image.code(exception.info.destroy),std::array<Va,1>{exception.object});
    if (resume<frame.image.module.base || resume-frame.image.module.base>=frame.image.module.size ||
        !(t.memory.rights(resume)&Execute)) malformed("catch continuation");
    next.rip=resume;
    throw GuestTransfer(next);
}

} // namespace transmute::win64::cxx
