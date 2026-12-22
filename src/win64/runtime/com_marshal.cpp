#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <random>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
using Identity=std::uint64_t;
using Guid=std::array<std::uint8_t,16>;
constexpr Guid unknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid global_class{0x23,3,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid global_id{0x46,1,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid agile_id{0x94,0x2b,0xea,0x94,0xcc,0xe9,0xe0,0x49,0xc0,0xff,0xee,0x64,0xca,0x8f,0x5b,0x90};
constexpr Guid marshal_id{3,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid free_class{0x3a,3,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Word invalid=0x80070057,bad_pointer=0x80004003,no_interface=0x80004002;
constexpr Word no_memory=0x8007000e,not_initialized=0x800401f0,wrong_thread=0x8001010e;
constexpr Word not_implemented=0x80004001,invalid_ref=0x8001011d,disconnected=0x800401fd;
constexpr Word short_write=0x8003001d,short_read=0x8003001e;
constexpr Word inproc=3,strong=1,weak=2,no_ping=4;
constexpr std::string_view prefix="COM.GIT.";
constexpr std::string_view free_prefix="COM.FTM.";
struct Failure { Word hr; };
bool failed(Word hr) { return (hr>>31)!=0; }

struct Scratch {
    VirtualMemory& vm;
    Va address;
    Scratch(VirtualMemory& vm,std::size_t length) : vm(vm),address(vm.allocate(length,true)) {
        if (!address) throw std::bad_alloc();
    }
    ~Scratch() { vm.release(address); }
};

template<class... Args>
Word invoke(Call& c,Va self,unsigned slot,Args... args) {
    if (!self) throw Failure{bad_pointer};
    const auto table=c.memory.read<Va>(self);
    if (!table || table>UINT64_MAX-slot*8) throw Failure{bad_pointer};
    const auto fn=c.memory.read<Va>(table+slot*8);
    if (!fn) throw Failure{bad_pointer};
    return Word(c.callback(fn,std::array<Va,1+sizeof...(Args)>{self,Va(args)...}));
}

template<class Run,class Cleanup>
Word balanced(Run run,Cleanup cleanup) {
    Word result;
    try { result=run(); }
    catch (...) {
        cleanup();
        throw;
    }
    cleanup();
    return result;
}

struct FreeThreaded {
    VirtualMemory& vm;
    Va inner{},outer{};
    Word references{1};
    bool disconnected{};
    explicit FreeThreaded(VirtualMemory& vm,Va outer) : vm(vm),outer(outer) {}
    ~FreeThreaded() { if (inner) vm.release(inner); }
    Va adapter() const { return inner+8; }
};
using Adapter=std::shared_ptr<FreeThreaded>;

struct Reference {
    Guid iid;
    Adapter adapter;
    Va object{};
    Identity apartment{};
    unsigned borrowers{};
    bool agile{},retired{};
};
using Ref=std::shared_ptr<Reference>;

// A stream contains a private, process-local capability. It never contains
// an object pointer, loader handle, path, host address or executable data.
// No external OBJREF representation is accepted by the in-process reader.
constexpr std::array<std::uint8_t,8> signature{'T','M','I','P',1,0,0,0};
struct Packet {
    std::array<std::uint8_t,8> header=signature;
    Guid key{},iid{};
    Word flags{},reserved{};
};
static_assert(sizeof(Packet)==48);
struct PacketRecord { Ref entry; Word flags{}; };

Word transfer(Call& c,VirtualMemory& vm,Va stream,Packet& packet,bool write) {
    Scratch temp(vm,sizeof(Packet)+sizeof(Word));
    const auto count=temp.address+sizeof(Packet);
    if (write) c.memory.write(temp.address,packet);
    const auto hr=invoke(c,stream,write ? 4 : 3,temp.address,sizeof(Packet),count);
    if (failed(hr)) return hr;
    if (c.memory.read<Word>(count)!=sizeof(Packet)) return write ? short_write : short_read;
    if (!write) packet=c.memory.read<Packet>(temp.address);
    return 0;
}
} // namespace

// https://learn.microsoft.com/windows/win32/api/objidl/nn-objidl-iglobalinterfacetable
// The process owns the table. An outstanding registration owns exactly
// one interface reference, even if the caller releases its GIT pointer.
// The apartment mutex protects identity and borrowing, never guest code.
struct Com::Marshaling {
    Com& owner;
    std::array<Va,6> methods{};
    std::array<Va,9> free_methods{};
    std::map<Va,Adapter> adapters;
    Va table{};
    Word references{},next_cookie{};
    std::map<Word,Ref> registrations;
    std::map<Guid,PacketRecord> packets;
    std::map<Identity,std::vector<Va>> deferred;

    explicit Marshaling(Com& com) : owner(com) {}
    ~Marshaling() { if (table) owner.vm_.release(table); }

    Identity identity(Va thread) const {
        const auto it=owner.apartments_.find(thread);
        return it==owner.apartments_.end() ? owner.mta_ : it->second.identity;
    }

    Word create(Call& c,const Guid& iid,Va out) {
        if (!out) return bad_pointer;
        auto& m=c.memory;
        m.write<Va>(out,0);
        if (iid!=unknown && iid!=global_id && iid!=agile_id) return no_interface;
        std::lock_guard lock(owner.mutex_);
        if (!table) {
            const auto address=owner.vm_.allocate(8+sizeof(methods));
            if (!address) return no_memory;
            try {
                m.write(address,address+8);
                m.write(address+8,methods);
            } catch (...) {
                owner.vm_.release(address);
                throw;
            }
            table=address;
        }
        m.write(out,table);
        ++references;
        return 0;
    }

    Va query(Call& c,Va object,const Guid& iid) {
        Scratch temp(owner.vm_,24);
        c.memory.write(temp.address,iid);
        const auto hr=invoke(c,object,0,temp.address,temp.address+16);
        if (failed(hr)) throw Failure{hr};
        const auto pointer=c.memory.read<Va>(temp.address+16);
        if (!pointer) throw Failure{no_interface};
        return pointer;
    }

    Va probe(Call& c,Va object,const Guid& iid) {
        try { return query(c,object,iid); }
        catch (const Failure& e) { if (e.hr!=no_interface) throw; }
        return 0;
    }

    Ref capture(Call& c,Identity apartment,Va object,const Guid& iid,const Adapter& supplied={}) {
        auto entry=std::make_shared<Reference>();
        entry->apartment=apartment;
        entry->iid=iid;
        if (!object) {
            entry->agile=true;
            return entry;
        }
        entry->object=query(c,object,iid);
        try {
            if (supplied) {
                entry->adapter=supplied;
                entry->agile=true;
            } else if (const auto marker=probe(c,entry->object,agile_id)) {
                entry->agile=true;
                invoke(c,marker,2);
            } else if (const auto pointer=probe(c,entry->object,marshal_id)) {
                // A custom IMarshal implementation is not proof of agility.
                // Only a live adapter issued by this process is recognized.
                {
                    std::lock_guard lock(owner.mutex_);
                    if (auto it=adapters.find(pointer);it!=adapters.end()) entry->adapter=it->second;
                }
                invoke(c,pointer,2);
                if (!entry->adapter) throw Failure{not_implemented};
                entry->agile=true;
            }
        } catch (...) {
            invoke(c,entry->object,2);
            throw;
        }
        return entry;
    }

    // Revoke is permitted in a foreign apartment. Queue a final release
    // of an STA-affine object for its owner instead of making a foreign
    // direct call. A borrower already running there can release it itself.
    Va retire(const Ref& entry,Identity caller) {
        const bool last=!entry->borrowers;
        const bool allowed=entry->agile || caller==entry->apartment;
        if (last && !allowed) deferred[entry->apartment].push_back(entry->object);
        entry->retired=true;
        return last && allowed ? entry->object : 0;
    }

    void finish(Call& c,const Ref& entry) {
        std::unique_lock lock(owner.mutex_);
        if (!--entry->borrowers && entry->retired && entry->object) {
            lock.unlock();
            invoke(c,entry->object,2);
        }
    }

    Word deliver(Call& c,Va thread,Identity apartment,const Ref& entry,const Guid& iid,Va out) {
        return balanced([&] {
            if (!entry->object) return 0u;
            auto result=query(c,entry->object,iid);
            return balanced([&] {
                std::lock_guard lock(owner.mutex_);
                if (identity(thread)!=apartment) return not_initialized;
                c.memory.write(out,result);
                result=0;
                return 0u;
            },[&] { if (result) invoke(c,result,2); });
        },[&] { finish(c,entry); });
    }

    Word put(Call& c,Va thread,Identity apartment) {
        const auto object=c.arg(1),iid=c.arg(2),out=c.arg(3);
        if (!object || !iid || !out) return invalid;
        c.memory.write<Word>(out,0);
        auto entry=capture(c,apartment,object,c.memory.read<Guid>(iid));
        return balanced([&] {
            std::lock_guard lock(owner.mutex_);
            if (identity(thread)!=apartment) return not_initialized;
            if (entry->adapter && entry->adapter->disconnected) return disconnected;
            if (registrations.size()>=65536) return no_memory;
            do { ++next_cookie; } while (!next_cookie || registrations.contains(next_cookie));
            registrations.emplace(next_cookie,entry);
            try { c.memory.write(out,next_cookie); }
            catch (...) { registrations.erase(next_cookie); throw; }
            entry.reset();
            return 0u;
        },[&] { if (entry) invoke(c,entry->object,2); });
    }

    Word table_call(std::string_view name,Call& c,Va thread,Identity apartment) {
        name.remove_prefix(prefix.size());
        std::unique_lock lock(owner.mutex_);
        if (!references || table!=c.arg(0)) return invalid;
        if (name=="0") {
            if (!c.arg(1)) return invalid;
            const auto iid=c.memory.read<Guid>(c.arg(1));
            lock.unlock();
            return create(c,iid,c.arg(2));
        }
        if (name=="1") return ++references;
        if (name=="2") return --references;
        if (name=="5" && c.arg(3)) c.memory.write<Va>(c.arg(3),0);
        if (!apartment || identity(thread)!=apartment) return not_initialized;
        if (name=="3") {
            lock.unlock();
            return put(c,thread,apartment);
        }
        if (name!="4" && name!="5") return invalid;
        const auto it=registrations.find(Word(c.arg(1)));
        if (it==registrations.end()) return invalid;
        const auto entry=it->second;
        if (name=="4") {
            const auto release=retire(entry,apartment);
            registrations.erase(it);
            lock.unlock();
            if (release) invoke(c,release,2);
            return 0;
        }
        if (!c.arg(2) || !c.arg(3)) return invalid;
        if (!entry->agile && entry->apartment!=apartment) return wrong_thread;
        const auto iid=c.memory.read<Guid>(c.arg(2));
        ++entry->borrowers;
        lock.unlock();
        return deliver(c,thread,apartment,entry,iid,c.arg(3));
    }

    Word make_stream(Call& c,Va& stream) {
        Scratch scratch(owner.vm_,8);
        const std::array<Va,3> args{0,1,scratch.address};
        Call nested(c.memory,args);
        const auto hr=Word(owner.stream("CreateStreamOnHGlobal",nested));
        if (!failed(hr)) stream=c.memory.read<Va>(scratch.address);
        return hr;
    }

    // https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-comarshalinterface
    // Publish only after a complete IStream::Write and, for the thread
    // helper, a successful rewind. A partial write conveys no capability.
    Word encode(Call& c,Va thread,Identity apartment,bool convenience,bool measure,const Adapter& adapter={}) {
        const unsigned base=adapter ? 1 : 0;
        const auto iid=c.arg(convenience ? 0 : base+1);
        const auto object=c.arg(convenience ? 1 : base+2);
        const auto sink=c.arg(convenience ? 2 : base);
        if (!iid || !sink || (!object && !convenience)) return invalid;
        if (convenience) c.memory.write<Va>(sink,0);
        else if (measure) c.memory.write<Word>(sink,0);
        if (!apartment) return not_initialized;
        const auto flags=convenience ? 0u : Word(c.arg(base+5));
        if (!convenience) {
            if (c.arg(base+4) || (flags&~7u) || (flags&3)==3) return invalid;
            if (Word(c.arg(base+3))!=inproc || (flags&weak)) return not_implemented;
        }
        auto entry=capture(c,apartment,object,c.memory.read<Guid>(iid),adapter);
        Va stream=convenience ? 0 : sink;
        return balanced([&] {
            if (measure) {
                c.memory.write<Word>(sink,sizeof(Packet));
                return 0u;
            }
            if (convenience) {
                const auto hr=make_stream(c,stream);
                if (failed(hr)) return hr;
            }
            Packet packet;
            packet.flags=flags&(strong|no_ping);
            packet.iid=entry->iid;
            std::random_device random;
            for (auto& byte : packet.key) byte=std::uint8_t(random());
            const auto sent=transfer(c,owner.vm_,stream,packet,true);
            if (failed(sent)) return sent;
            if (convenience) {
                const auto hr=invoke(c,stream,5,0,0,0);
                if (failed(hr)) return hr;
            }
            std::lock_guard lock(owner.mutex_);
            if (identity(thread)!=apartment) return not_initialized;
            if (entry->adapter && entry->adapter->disconnected) return disconnected;
            if (packets.size()>=65536 || !packets.emplace(packet.key,PacketRecord{entry,packet.flags}).second)
                return no_memory;
            if (convenience) {
                try { c.memory.write(sink,stream); }
                catch (...) { packets.erase(packet.key); throw; }
            }
            entry.reset();
            return 0u;
        },[&] {
            if (!entry) return;
            if (convenience && stream) invoke(c,stream,2);
            if (entry->object) invoke(c,entry->object,2);
        });
    }

    // https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-coreleasemarshaldata
    // Only the sender's apartment can cancel. A normal packet transfers a
    // single reference, while a strong table packet survives repeated reads.
    Word decode(Call& c,Va thread,Identity apartment,bool cancel,unsigned base=0) {
        const auto stream=c.arg(base),out=cancel ? 0 : c.arg(base+2);
        if (!stream || (!cancel && (!c.arg(base+1) || !out))) return invalid;
        if (out) c.memory.write<Va>(out,0);
        if (!apartment) return not_initialized;
        const auto requested=cancel ? Guid{} : c.memory.read<Guid>(c.arg(base+1));
        Packet packet;
        const auto hr=transfer(c,owner.vm_,stream,packet,false);
        if (failed(hr)) return hr;
        if (packet.header!=signature || packet.reserved) return invalid_ref;
        std::unique_lock lock(owner.mutex_);
        if (identity(thread)!=apartment) return not_initialized;
        const auto it=packets.find(packet.key);
        if (it==packets.end()) return disconnected;
        const auto entry=it->second.entry;
        if (it->second.flags!=packet.flags || entry->iid!=packet.iid) return invalid_ref;
        if (apartment!=entry->apartment && (cancel || !entry->agile)) return wrong_thread;
        if (cancel) {
            const auto release=retire(entry,apartment);
            packets.erase(it);
            lock.unlock();
            if (release) invoke(c,release,2);
            return 0;
        }
        ++entry->borrowers;
        if (!(packet.flags&strong)) {
            entry->retired=true;
            packets.erase(it);
        }
        lock.unlock();
        return deliver(c,thread,apartment,entry,requested==Guid{} ? packet.iid : requested,out);
    }

    // https://learn.microsoft.com/windows/win32/com/aggregation
    // Only the nondelegating inner IUnknown owns a private reference count.
    // Interface identity and references on IMarshal belong to the controller.
    Word create_free(Call& c) {
        const auto outer=c.arg(0),out=c.arg(1);
        if (!out) return bad_pointer;
        auto& m=c.memory;
        m.write<Va>(out,0);
        if (outer && !m.read<Va>(outer)) return invalid;
        auto object=std::make_shared<FreeThreaded>(owner.vm_,outer);
        const auto inner=object->inner=owner.vm_.allocate(16+sizeof(free_methods));
        if (!inner) return no_memory;
        m.write(inner,inner+16);
        m.write(inner+8,inner+16);
        m.write(inner+16,free_methods);
        std::lock_guard lock(owner.mutex_);
        if (!adapters.emplace(object->adapter(),object).second) return no_memory;
        try { m.write(out,inner); }
        catch (...) { adapters.erase(object->adapter()); throw; }
        return 0;
    }

    // Drop queued references before invoking a controlling object's Release.
    // An in-flight query continues to own its borrow until the caller returns.
    Word disconnect(Call& c,const Adapter& object) {
        std::vector<Va> pending;
        {
            std::lock_guard lock(owner.mutex_);
            pending.reserve(packets.size()+registrations.size());
            object->disconnected=true;
            auto remove=[&](const Ref& entry) {
                if (entry->adapter!=object) return false;
                if (const auto release=retire(entry,entry->apartment)) pending.push_back(release);
                return true;
            };
            std::erase_if(packets,[&](const auto& pair) { return remove(pair.second.entry); });
            std::erase_if(registrations,[&](const auto& pair) { return remove(pair.second); });
        }
        for (auto release : pending) invoke(c,release,2);
        return 0;
    }

    // https://learn.microsoft.com/windows/win32/api/combaseapi/nf-combaseapi-cocreatefreethreadedmarshaler
    Word delegated(Call& c,std::string_view name,Va thread,Identity apartment) {
        name.remove_prefix(free_prefix.size());
        if (name.size()!=1 || name[0]<'0' || name[0]>'8') return invalid;
        const auto slot=unsigned(name[0]-'0');
        const auto self=c.arg(0);
        std::unique_lock lock(owner.mutex_);
        auto it=adapters.find(self);
        const bool inner=it==adapters.end();
        if (inner) {
            if (slot>=3 || self>UINT64_MAX-8) return invalid;
            it=adapters.find(self+8);
            if (it==adapters.end()) return bad_pointer;
        }
        const auto object=it->second;
        const auto outer=object->outer;
        if (!inner && outer && slot<3) {
            lock.unlock();
            return slot==0 ? invoke(c,outer,0,c.arg(1),c.arg(2)) : invoke(c,outer,slot);
        }
        if (!slot) {
            const auto iid=c.arg(1),out=c.arg(2);
            if (!iid || !out) return bad_pointer;
            const auto wanted=c.memory.read<Guid>(iid);
            c.memory.write<Va>(out,0);
            if (wanted!=unknown && wanted!=marshal_id) return no_interface;
            if (wanted==marshal_id && outer) {
                lock.unlock();
                invoke(c,outer,1);
                try { c.memory.write(out,object->adapter()); }
                catch (...) { invoke(c,outer,2); throw; }
            } else {
                c.memory.write(out,wanted==unknown ? object->inner : object->adapter());
                ++object->references;
            }
            return 0;
        }
        if (slot==1) return ++object->references;
        if (slot==2) {
            if (!--object->references) adapters.erase(it);
            return object->references;
        }
        if (object->disconnected && slot!=8) return disconnected;
        lock.unlock();
        if (slot==8) return c.arg(1) ? invalid : disconnect(c,object);
        if (!apartment) return not_initialized;
        if (slot==3 || slot==4) {
            if (!c.arg(1) || !c.arg(6)) return bad_pointer;
            (void)c.memory.read<Guid>(c.arg(1));
            const auto flags=Word(c.arg(5));
            if (c.arg(4) || (flags&~7u) || (flags&3)==3) return invalid;
            if (Word(c.arg(3))!=inproc || (flags&weak)) return not_implemented;
            if (slot==3) c.memory.write(c.arg(6),free_class);
            else c.memory.write<Word>(c.arg(6),sizeof(Packet));
            return 0;
        }
        if (slot==5) return encode(c,thread,apartment,false,false,object);
        return decode(c,thread,apartment,slot==7,1);
    }

    void detach(Call* cleanup,Identity apartment) {
        std::vector<Va> pending;
        {
            std::lock_guard lock(owner.mutex_);
            if (auto it=deferred.find(apartment);it!=deferred.end()) {
                pending=std::move(it->second);
                deferred.erase(it);
            }
            std::erase_if(registrations,[&](const auto& pair) {
                if (pair.second->apartment!=apartment) return false;
                if (const auto release=retire(pair.second,apartment)) pending.push_back(release);
                return true;
            });
            std::erase_if(packets,[&](const auto& pair) {
                if (pair.second.entry->apartment!=apartment) return false;
                if (const auto release=retire(pair.second.entry,apartment)) pending.push_back(release);
                return true;
            });
        }
        if (cleanup) for (auto object : pending) invoke(*cleanup,object,2);
    }

    Word call(std::string_view name,Call& c,Va thread) {
        std::unique_lock lock(owner.mutex_);
        const auto apartment=identity(thread);
        if (auto it=deferred.find(apartment);it!=deferred.end()) {
            auto pending=std::move(it->second);
            deferred.erase(it);
            lock.unlock();
            for (auto object : pending) invoke(c,object,2);
        } else lock.unlock();
        if (name.starts_with(prefix)) return table_call(name,c,thread,apartment);
        if (name=="CoCreateFreeThreadedMarshaler") return create_free(c);
        if (name.starts_with(free_prefix)) return delegated(c,name,thread,apartment);
        if (name=="CoGetInterfaceAndReleaseStream") {
            // This API always relinquishes the caller's stream reference,
            // including on validation, lookup and QueryInterface failures.
            const auto stream=c.arg(0);
            return balanced([&] { return decode(c,thread,apartment,false); },[&] {
                if (stream) invoke(c,stream,2);
            });
        }
        if (name=="CoReleaseMarshalData" || name=="CoUnmarshalInterface")
            return decode(c,thread,apartment,name=="CoReleaseMarshalData");
        return encode(c,thread,apartment,name=="CoMarshalInterThreadInterfaceInStream",name=="CoGetMarshalSizeMax");
    }
};

void Com::bind_marshal(const RegisterService& service) {
    marshaling_=std::make_shared<Marshaling>(*this);
    for (unsigned i=0;i<marshaling_->methods.size();++i)
        marshaling_->methods[i]=service(std::string(prefix)+std::to_string(i));
    for (unsigned i=0;i<marshaling_->free_methods.size();++i)
        marshaling_->free_methods[i]=service(std::string(free_prefix)+std::to_string(i));
    add_class(global_class,[state=marshaling_](Call& c,const Guid& iid,Va out) {
        return state->create(c,iid,out);
    });
}

void Com::detach_marshal(Call* cleanup,std::uint64_t apartment) {
    if (marshaling_) marshaling_->detach(cleanup,apartment);
}

Va Com::marshal_call(std::string_view name,Call& c,Va thread) {
    if (!marshaling_) return no_interface;
    try { return marshaling_->call(name,c,thread); }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const Failure& e) { return e.hr; }
    catch (const std::bad_alloc&) { return no_memory; }
}

} // namespace transmute::win64
