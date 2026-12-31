#include "win64/abi/cxx_eh.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace transmute::win64::cxx {

// While a catch executes, a bare throw refers to the same exception object.
// Lifetime and scope belong to this guest stack, including nested callbacks.
struct ActiveCatch {
    const ActiveCatch* previous;
    const SehException& record;
    Va proc, frame, destroy;
    std::int32_t catch_state;
    const Cpu& parent;
    // A catch nested inside another catch can branch back to a live
    // funclet. Its stack and nonvolatiles differ from the parent function.
    Va containing_entry;
    const Cpu& containing_context;
    Va containing_stack;
    // Set for a catch without a frame handler of its own, as MSVC writes it
    // for __CxxFrameHandler4 when nothing in the catch needs cleaning up:
    // the call in the containing frame that threw. The frame is passed again
    // at this place, in the state of the catch.
    Va passed_at;
};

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
        // A terminator at the end of a page must not probe the next
        // page (which may be guarded or outside this image).
        std::array<char,64> bytes;
        while (name.size()<limit) {
            const auto at=ptr+name.size();
            const auto count=std::min<std::size_t>({bytes.size(),limit-name.size(),page_size-at%page_size});
            memory.read(at,bytes.data(),count);
            const auto end=std::find(bytes.begin(),bytes.begin()+count,'\0');
            name.append(bytes.begin(),end);
            if (end!=bytes.begin()+count) {
                if (name.empty()) malformed("empty type name");
                return name;
            }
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

struct Entry;
struct Catch {
    Handler handler;
    Type type;
    Signed state;
    const Entry* entry;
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

// Both frame-handler formats are decoded into one description: an
// IP-to-state map, per-state unwind actions and try blocks with handlers.
struct Unwind {
    enum Kind : Word { none, destroy, destroy_pointer, funclet };
    Signed next;
    Word kind, proc;
    Signed offset; // frame offset of the object, or of a pointer to it
};
struct Entry {
    Handler handler;
    std::array<Word,2> continuations{}; // image RVAs chosen by the catch's return index
    unsigned continuation_count{};
};
struct TryBlock {
    Signed low, high, last_catch;
    std::vector<Entry> handlers;
};

// FH4 metadata stores most integers in a variable-length encoding: the
// count of trailing one bits in the first byte gives the length (0..3 ones
// for 1..4 bytes holding 7, 14, 21 or 28 bits above the tag; four ones for a
// plain 32-bit value in the next four bytes). Displacements are raw 32-bit
// image-relative values.
struct Reader {
    const Image& image;
    Word rva;
    std::uint8_t byte() { return image.read<std::uint8_t>(rva++); }
    Word raw() {
        const auto value=image.read<Word>(rva);
        rva+=4;
        return value;
    }
    Word compressed() {
        const auto first=image.read<std::uint8_t>(rva);
        unsigned length=1;
        while (length<5 && (first>>(length-1)&1)) ++length;
        if (length==5) {
            ++rva;
            return raw();
        }
        Word value=first;
        for (unsigned i=1;i<length;++i) value|=Word(image.read<std::uint8_t>(rva+i))<<(8*i);
        rva+=length;
        return value>>length;
    }
};

struct Frame {
    Image image;
    std::vector<State> states;
    std::vector<TryBlock> tries;
    std::vector<Unwind> unwind;
    Signed state;

    Frame(Memory& memory,const SehCallbacks& hooks,Va pc,Va base,Va data,Word function,bool fh4)
        : image(memory,hooks,pc) {
        if (base!=image.module.base || data<base || data-base>=image.module.size) malformed("function data");
        const auto pointer=image.read<Word>(static_cast<Word>(data-base));
        if (fh4) decode4(pointer,function);
        else decode3(pointer);
        Word previous{};
        for (const auto& entry : states) {
            if (entry.ip<previous || entry.ip>=image.module.size || entry.state< -1 ||
                entry.state>=static_cast<Signed>(unwind.size())) malformed("IP to state map");
            previous=entry.ip;
        }
        for (const auto& u : unwind)
            if (u.next< -1 || u.next>=static_cast<Signed>(unwind.size())) malformed("unwind transition");
        for (const auto& b : tries)
            if (b.low<0 || b.high<b.low || b.last_catch<b.high ||
                b.last_catch>=static_cast<Signed>(unwind.size()) || b.handlers.empty()) malformed("try range");
        state=state_at(pc);
    }

    void decode3(Word pointer) {
        const auto info=image.read<FrameInfo>(pointer);
        if ((info.signature&0x1fffffff)!=(magic+2)) malformed("unsupported frame version");
        if (info.states>max_entries) malformed("unwind state count");
        states=image.array<State>(info.ip_map,info.ip_count);
        for (const auto& a : image.array<Action>(info.actions,info.states))
            unwind.push_back({a.next,a.proc ? Word(Unwind::funclet) : Word(Unwind::none),a.proc,0});
        for (const auto& b : image.array<Block>(info.tries,info.blocks)) {
            TryBlock block{b.low,b.high,b.last_catch,{}};
            for (const auto& h : image.array<Handler>(b.handlers,b.count)) block.handlers.push_back({h});
            tries.push_back(std::move(block));
        }
    }

    void decode4(Word pointer,Word function) {
        Reader info{image,pointer};
        const auto header=info.byte();
        const bool separated=header&2, bbt=header&4, has_unwind=header&8, has_tries=header&16;
        if (bbt) info.compressed();
        const auto unwind_map=has_unwind ? info.raw() : 0;
        const auto try_map=has_tries ? info.raw() : 0;
        auto ip_map=info.raw();
        if (separated) {
            // One IP-to-state map per code segment, keyed by its start RVA.
            Reader segments{image,ip_map};
            const auto count=segments.compressed();
            if (count>max_entries) malformed("segment count");
            ip_map=0;
            for (Word i=0;i<count;++i) {
                const auto start=segments.raw(), map=segments.raw();
                if (start==function) ip_map=map;
            }
            if (!ip_map) malformed("separated code segment");
        }
        if (unwind_map) {
            Reader map{image,unwind_map};
            const auto count=map.compressed();
            if (count>max_entries) malformed("unwind state count");
            std::vector<Word> offsets, nexts;
            offsets.reserve(count);
            nexts.reserve(count);
            unwind.reserve(count);
            for (Word i=0;i<count;++i) {
                const auto at=map.rva-unwind_map;
                const auto word=map.compressed();
                Unwind entry{-1,word&3,0,0};
                if (entry.kind!=Unwind::none) entry.proc=map.raw();
                if (entry.kind==Unwind::destroy || entry.kind==Unwind::destroy_pointer)
                    entry.offset=static_cast<Signed>(map.compressed());
                offsets.push_back(at);
                nexts.push_back(word>>2);
                unwind.push_back(entry);
            }
            // Each entry names the next (outer) state by its byte distance
            // back from itself; distances reaching the count end the chain.
            for (Word i=0;i<count;++i) {
                if (nexts[i]>offsets[i]) malformed("unwind transition");
                const auto target=offsets[i]-nexts[i];
                if (target<offsets.front()) continue;
                // Map entries occupy consecutive nonempty byte ranges,
                // so their starting offsets are strictly increasing.
                const auto found=std::lower_bound(offsets.begin(),offsets.end(),target);
                if (found==offsets.end() || *found!=target) malformed("unwind transition");
                unwind[i].next=static_cast<Signed>(found-offsets.begin());
            }
        }
        {
            Reader map{image,ip_map};
            const auto count=map.compressed();
            if (count>max_entries) malformed("IP to state count");
            states.reserve(count);
            Word ip=function;
            for (Word i=0;i<count;++i) {
                ip+=map.compressed();
                states.push_back({ip,static_cast<Signed>(map.compressed())-1});
            }
        }
        if (try_map) {
            Reader map{image,try_map};
            const auto count=map.compressed();
            if (count>max_entries) malformed("try block count");
            tries.reserve(count);
            for (Word i=0;i<count;++i) {
                TryBlock block{};
                block.low=static_cast<Signed>(map.compressed());
                block.high=static_cast<Signed>(map.compressed());
                block.last_catch=static_cast<Signed>(map.compressed());
                Reader handlers{image,map.raw()};
                const auto handler_count=handlers.compressed();
                if (handler_count>max_entries) malformed("handler count");
                block.handlers.reserve(handler_count);
                for (Word j=0;j<handler_count;++j) {
                    const auto bits=handlers.byte();
                    Entry entry{};
                    if (bits&1) entry.handler.flags=handlers.compressed();
                    if (bits&2) entry.handler.name=handlers.raw();
                    if (bits&4) entry.handler.slot=static_cast<Signed>(handlers.compressed());
                    entry.handler.proc=handlers.raw();
                    entry.continuation_count=(bits>>4)&3;
                    if (entry.continuation_count>2) malformed("continuation count");
                    for (unsigned k=0;k<entry.continuation_count;++k)
                        entry.continuations[k]=bits&8 ? handlers.raw() : function+handlers.compressed();
                    block.handlers.push_back(entry);
                }
                tries.push_back(std::move(block));
            }
        }
    }

    Signed state_at(Va pc) const {
        if (pc<image.module.base || pc-image.module.base>=image.module.size) return -1;
        const auto next=std::ranges::upper_bound(states,pc-image.module.base,{},&State::ip);
        return next==states.begin() ? -1 : (next-1)->state;
    }

    std::optional<Catch> select(const Thrown& object) const {
        for (const auto& b : tries) {
            if (state<b.low || state>b.high) continue;
            for (const auto& e : b.handlers)
                if (auto match=object.match(image,e.handler)) return Catch{e.handler,*match,b.high+1,&e};
        }
        return {};
    }

    Signed target_state(Va target) const {
        for (const auto& b : tries) {
            if (state<b.low || state>b.high) continue;
            for (const auto& e : b.handlers)
                if (image.module.base+e.handler.proc==target) return b.low-1;
        }
        return state_at(target);
    }

    void cleanup(GuestThread& t,Va frame,bool last,Va target,const ActiveCatch* active,
                 const SehException& in_flight) const {
        if (state<0) return;
        const auto stop=last ? target_state(target) : -1;
        struct Cleanup { Va pc, object; bool destroy; };
        std::vector<Cleanup> pending;
        for (auto i=state;i>stop;) {
            const auto& a=unwind.at(i);
            if (a.next>=i) malformed("unwind transition");
            switch (a.kind) {
            case Unwind::funclet: pending.push_back({image.code(a.proc),0,false}); break;
            case Unwind::destroy: pending.push_back({image.code(a.proc),frame+a.offset,true}); break;
            case Unwind::destroy_pointer:
                pending.push_back({image.code(a.proc),t.memory.read<Va>(frame+a.offset),true});
                break;
            default: break;
            }
            // Several active catches can share the same parent frame.
            // Retire each exception at its own state transition, unless
            // that exact object is being rethrown outside this scope.
            for (auto scope=active;scope && scope->frame==frame;scope=scope->previous) {
                if (!scope->destroy || i<scope->catch_state || a.next>=scope->catch_state) continue;
                const auto object=scope->record.arguments.at(1);
                const bool rethrow=in_flight.code==exception_code && in_flight.arguments.size()==4 &&
                                   in_flight.arguments[1]==object;
                if (!rethrow && std::ranges::none_of(pending,[&](const Cleanup& item){
                        return item.destroy && item.object==object && item.pc==scope->destroy; }))
                    pending.push_back({scope->destroy,object,true});
            }
            i=a.next;
        }
        for (const auto& action : pending) {
            if (action.destroy) t.call(action.pc,std::array<Va,1>{action.object});
            else t.call(action.pc,std::array<Va,2>{0,frame});
        }
    }
};

} // namespace

CurrentException current_exception(const GuestThread& t) {
    CurrentException result;
    for (auto scope=t.active_catch;scope;scope=scope->previous) ++result.depth;
    if (t.active_catch) {
        result.record=&t.active_catch->record;
        result.context=&t.active_catch->parent;
    }
    return result;
}

SehException make_exception(GuestThread& t,Call& c,const SehCallbacks& hooks) {
    const auto object=c.arg(0), metadata=c.arg(1);
    if (!object && !metadata) {
        if (!t.active_catch) throw std::runtime_error("C++ rethrow outside a catch");
        return {exception_code,1,0,t.active_catch->record.arguments};
    }
    const auto source=Image(t.memory,hooks,metadata);
    return {exception_code,1,0,{magic,object,metadata,source.module.base}};
}

Va frame_handler(GuestThread& t,Call& c,const SehCallbacks& hooks,bool fh4) {
    const auto record=read_exception_record(t.memory,c.arg(0));
    const auto stack=c.arg(1);
    const auto dispatch=t.memory.read<std::array<Va,10>>(c.arg(3));
    const auto target=dispatch[4];
    const auto function_rva=t.memory.read<Word>(dispatch[2]);
    Frame frame(t.memory,hooks,dispatch[0],dispatch[1],dispatch[7],function_rva,fh4);
    const auto function=frame.image.module.base+function_rva;
    auto active=t.active_catch;
    const auto passes=[&](const ActiveCatch& scope) {
        return scope.passed_at && scope.passed_at==dispatch[0] && scope.containing_stack==stack;
    };
    while (active && active->proc!=function && !passes(*active)) active=active->previous;
    if (active && passes(*active)) frame.state=active->catch_state;
    const auto parent=active ? active->frame : stack;
    if (record.flags&2) {
        frame.cleanup(t,parent,record.flags&0x20,target,active,record);
        return 1; // ExceptionContinueSearch
    }
    if (record.code!=exception_code || record.arguments.size()!=4 || record.arguments[0]!=magic) {
        // A structured exception reaching a frame with try blocks goes
        // through the thread's _set_se_translator function first. If it
        // throws, the C++ exception replaces this one from the fault site.
        const auto& translator=t.se_translator;
        if (record.code!=exception_code && translator.handler && translator.pointers && t.exception_depth &&
            t.exception_depth<=t.exception_limit && std::ranges::any_of(frame.tries,[&](const TryBlock& b) {
                return frame.state>=b.low && frame.state<=b.high; })) {
            const auto pointers=translator.pointers+16*(t.exception_depth-1);
            t.memory.write(pointers,std::array<Va,2>{c.arg(0),c.arg(2)});
            t.call(translator.handler,std::array<Va,2>{record.code,pointers});
        }
        return 1;
    }
    const Thrown exception(t.memory,hooks,record);
    const auto selected=frame.select(exception);
    if (!selected) return 1;
    if (!t.exception_origin || t.exception_depth>=t.exception_limit) malformed("no active exception frame");
    const auto proc=frame.image.code(selected->handler.proc);

    // Stay below the throw site while constructing the catch variable,
    // invoking destruction funclets and running the catch. Its return value
    // names the continuation in the original function, not a C++ result.
    auto next=*t.exception_origin;
    const auto scratch=t.exception_page();
    struct Restore { unsigned& depth; ~Restore() { --depth; } } restore{t.exception_depth};
    auto owner=next;
    if (active) owner=active->parent;
    else read_context(t.memory,dispatch[5],owner);
    const auto caller=virtual_unwind(t.memory,frame.image.module,owner).caller;
    auto destroy=exception.info.destroy ? exception.image.code(exception.info.destroy) : 0;
    if (destroy && active) {
        // A bare throw may be caught inside the very catch which owns the
        // object. It remains alive until the last retaining scope exits.
        const auto stop=frame.target_state(proc);
        for (auto scope=active;scope && scope->frame==parent;scope=scope->previous)
            if (scope->catch_state<=stop && scope->record.arguments.at(1)==exception.object) destroy=0;
    }
    exception.bind(t,*selected,parent);
    unwind_seh(next,t.memory,record,hooks,scratch,stack,proc,0);
    // A catch with a frame handler runs the cleanup of the whole function
    // when it is left, so the walk goes on behind that function.
    const bool handled=has_handler(t.memory,frame.image.module,proc);
    auto passed=next;
    passed.rip=dispatch[0];
    const ActiveCatch activation{t.active_catch,record,proc,parent,destroy,selected->state,
                                 owner,dispatch[2],next,stack,handled ? 0 : dispatch[0]};
    Va resume;
    {
        struct Reset {
            GuestThread& thread;
            const ActiveCatch* previous;
            ~Reset() { thread.active_catch=previous; }
        } reset{t,t.active_catch};
        t.active_catch=&activation;
        // The handler is now active: the exception is no longer uncaught.
        if (t.uncaught_cell) {
            const auto pending=t.memory.read<Signed>(t.uncaught_cell);
            if (pending>0) t.memory.write<Signed>(t.uncaught_cell,pending-1);
        }
        resume=t.call(proc,std::array<Va,2>{0,parent},true,handled ? &caller : &passed);
    }
    if (destroy) t.call(destroy,std::array<Va,1>{exception.object});
    // An FH4 catch may return an index into its continuation addresses.
    if (const auto* entry=selected->entry; entry && resume<entry->continuation_count)
        resume=frame.image.module.base+entry->continuations[resume];
    if (resume<frame.image.module.base || resume-frame.image.module.base>=frame.image.module.size ||
        !(t.memory.rights(resume)&Execute)) malformed("catch continuation");
    if (active) {
        const auto entry=lookup_runtime_function(t.memory,frame.image.module,resume);
        const Cpu* continuation=&owner;
        for (auto scope=&activation;scope && scope->frame==parent;scope=scope->previous) {
            if (entry && entry==scope->containing_entry) {
                continuation=&scope->containing_context;
                break;
            }
        }
        next=*continuation;
    }
    next.rip=resume;
    throw GuestTransfer(next);
}

} // namespace transmute::win64::cxx
