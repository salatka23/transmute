#include "win64/runtime/automation.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/registry.hpp"
#include "win64/runtime/typelib.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <fstream>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// Type libraries: LoadTypeLib(Ex), LoadRegTypeLib, (Un)RegisterTypeLib,
// QueryPathOfRegTypeLib, CreateTypeLib(2) and DispCallFunc, with ITypeLib2,
// ITypeInfo2, ITypeComp, ICreateTypeLib2 and ICreateTypeInfo2 over the model
// in typelib.hpp. Interface layouts and semantics follow Microsoft Learn
// (oaidl.h interfaces) and [MS-OAUT]:
// https://learn.microsoft.com/windows/win32/api/oaidl/nn-oaidl-itypeinfo
// https://learn.microsoft.com/windows/win32/api/oaidl/nn-oaidl-icreatetypeinfo2
// A dual interface is stored once. Its TKIND_DISPATCH view flattens the
// IUnknown/IDispatch chain and presents FUNC_DISPATCH members; the
// TKIND_INTERFACE view (hreftype -2 from GetRefTypeOfImplType(-1)) presents
// the stored vtable members.

namespace transmute::win64 {
using namespace typelib;
namespace {
using Short=std::uint16_t;
using Word=std::uint32_t;
using Long=std::int32_t;
constexpr Word ok=0, invalid=0x80070057, bad_pointer=0x80004003, no_interface=0x80004002;
constexpr Word not_implemented=0x80004001, no_memory=0x8007000e, access_denied=0x80030005;
constexpr Word unknown_name=0x80020006, no_member=0x80020003, bad_count=0x8002000e, mismatch=0x80020005;
constexpr Word no_parameter=0x80020004;
constexpr Word element_not_found=0x8002802b, name_conflict=0x8002802c, cant_load=0x80029c4a;
constexpr Word not_registered=0x8002801d, bad_module_kind=0x800288bd, wrong_type_kind=0x8002802a;
constexpr Word type_mismatch=0x80028ca0, io_error=0x80028ca2;
constexpr Word none=0xffffffff;
constexpr Long member_nil=-1;
constexpr Short fretval=8, fout=2, fopt=16, fhasdefault=32, fin=1;
constexpr Short fdual=0x40, fdispatchable=0x1000, foleautomation=0x100;
enum Kind : Word { Enum, Record, Module, Interface, Dispatch, Coclass, Alias, Union };

constexpr Guid make_guid(Word a,Short b,Short c,std::array<std::uint8_t,8> d) {
    Guid g{};
    for (int i=0;i<4;++i) g[i]=std::uint8_t(a>>(8*i));
    g[4]=std::uint8_t(b); g[5]=std::uint8_t(b>>8);
    g[6]=std::uint8_t(c); g[7]=std::uint8_t(c>>8);
    for (int i=0;i<8;++i) g[8+i]=d[i];
    return g;
}
constexpr std::array<std::uint8_t,8> ole_tail{0xc0,0,0,0,0,0,0,0x46};
constexpr Guid iid_unknown=make_guid(0,0,0,ole_tail);
constexpr Guid iid_dispatch=make_guid(0x00020400,0,0,ole_tail);
constexpr Guid iid_typeinfo=make_guid(0x00020401,0,0,ole_tail);
constexpr Guid iid_typelib=make_guid(0x00020402,0,0,ole_tail);
constexpr Guid iid_typecomp=make_guid(0x00020403,0,0,ole_tail);
constexpr Guid iid_enumvariant=make_guid(0x00020404,0,0,ole_tail);
constexpr Guid iid_createtypeinfo=make_guid(0x00020405,0,0,ole_tail);
constexpr Guid iid_createtypelib=make_guid(0x00020406,0,0,ole_tail);
constexpr Guid iid_createtypeinfo2=make_guid(0x0002040e,0,0,ole_tail);
constexpr Guid iid_createtypelib2=make_guid(0x0002040f,0,0,ole_tail);
constexpr Guid iid_typelib2=make_guid(0x00020411,0,0,ole_tail);
constexpr Guid iid_typeinfo2=make_guid(0x00020412,0,0,ole_tail);
constexpr Guid libid_stdole=make_guid(0x00020430,0,0,ole_tail);
constexpr Guid psoa_interface=make_guid(0x00020424,0,0,ole_tail);
constexpr Guid psdispatch=make_guid(0x00020420,0,0,ole_tail);

Text guid_text(const Guid& g) {
    constexpr char16_t hex[]=u"0123456789ABCDEF";
    constexpr int order[]{3,2,1,0,-1,5,4,-1,7,6,-1,8,9,-1,10,11,12,13,14,15};
    Text out=u"{";
    for (const int i : order) {
        if (i<0) { out+=u'-'; continue; }
        out+=hex[g[i]>>4];
        out+=hex[g[i]&15];
    }
    return out+u"}";
}

Type base(Short vt) { Type t; t.vt=vt; return t; }
Type pointer_to(Type inner) { Type t; t.vt=26; t.inner=std::make_shared<Type>(std::move(inner)); return t; }
Type user(Word href) { Type t; t.vt=29; t.href=href; return t; }

// Guest memory images built with relative pointers, then committed once.
struct Arena {
    std::vector<std::uint8_t> bytes;
    std::vector<std::size_t> fixups;
    std::size_t alloc(std::size_t n) {
        const auto at=(bytes.size()+7)&~std::size_t(7);
        bytes.resize(at+n);
        return at;
    }
    template<class T> void put(std::size_t at,T v) { std::memcpy(bytes.data()+at,&v,sizeof(T)); }
    void ptr(std::size_t at,std::size_t target) { put<std::uint64_t>(at,target); fixups.push_back(at); }
    Va commit(Memory& m,VirtualMemory& vm) {
        const auto base=vm.allocate(std::max<std::size_t>(bytes.size(),8),true);
        if (!base) throw std::bad_alloc();
        for (const auto at : fixups) {
            std::uint64_t v;
            std::memcpy(&v,bytes.data()+at,8);
            v+=base;
            std::memcpy(bytes.data()+at,&v,8);
        }
        m.write(base,bytes.data(),bytes.size());
        return base;
    }
};

void typedesc(Arena& a,std::size_t at,const Type& t,unsigned depth=0) {
    a.put<Short>(at+8,t.vt);
    if (depth>32) return;
    if ((t.vt==26 || t.vt==27) && t.inner) {
        const auto inner=a.alloc(16);
        a.ptr(at,inner);
        typedesc(a,inner,*t.inner,depth+1);
    } else if (t.vt==28 && t.inner) {
        const auto array=a.alloc(20+8*std::max<std::size_t>(1,t.bounds.size()));
        a.ptr(at,array);
        typedesc(a,array,*t.inner,depth+1);
        a.put<Short>(array+16,Short(t.bounds.size()));
        for (std::size_t i=0;i<t.bounds.size();++i) {
            a.put<Word>(array+20+8*i,t.bounds[i].first);
            a.put<Long>(array+24+8*i,t.bounds[i].second);
        }
    } else if (t.vt==29) a.put<Word>(at,t.href);
}

Type read_type(Memory& m,Va at,unsigned depth=0) {
    if (!at || depth>32) throw std::invalid_argument("type");
    Type t;
    t.vt=m.read<Short>(at+8);
    const auto payload=m.read<Va>(at);
    if (t.vt==26 || t.vt==27) t.inner=std::make_shared<Type>(read_type(m,payload,depth+1));
    else if (t.vt==28) {
        t.inner=std::make_shared<Type>(read_type(m,payload,depth+1));
        const auto dims=m.read<Short>(payload+16);
        for (Short i=0;i<dims && i<64;++i)
            t.bounds.emplace_back(m.read<Word>(payload+20+8*i),m.read<Long>(payload+24+8*i));
    } else if (t.vt==29) t.href=Word(payload);
    return t;
}

unsigned size_of(Short vt) {
    switch (vt) {
    case 16: case 17: return 1;
    case 2: case 18: case 11: return 2;
    case 3: case 4: case 10: case 19: case 22: case 23: case 25: return 4;
    case 12: return 24;
    case 14: return 16;
    default: return 8;
    }
}

struct Pending {
    VirtualMemory& vm;
    Va address{};
    ~Pending() { if (address) vm.release(address); }
};

} // namespace

struct Automation::TypeLibs {
    struct LibObj;
    struct InfoObj {
        std::shared_ptr<LibObj> lib;
        std::size_t index{};
        bool iface{}; // the TKIND_INTERFACE view of a dual interface
        Va self{};
        Word refs{1};
        ~InfoObj();
    };
    struct LibObj {
        TypeLibs& owner;
        std::shared_ptr<Library> model;
        Va self{};
        Word refs{1};
        bool writable{}, laid_out{};
        Text key;
        std::map<std::pair<std::size_t,bool>,std::weak_ptr<InfoObj>> views;
        std::vector<std::shared_ptr<LibObj>> imports;
        explicit LibObj(TypeLibs& o) : owner(o) {}
        ~LibObj();
    };

    Automation& owner;
    VirtualMemory& vm;
    Files* files{};
    Registry* registry{};
    HostImage host_image;
    std::array<Va,17> lib_slots{},clib_slots{};
    std::array<Va,5> lcomp_slots{},icomp_slots{};
    std::array<Va,37> info_slots{};
    std::array<Va,41> cinfo_slots{};
    std::array<Va,6> tables{}; // shared guest vtables
    std::recursive_mutex mutex;
    // Each object publishes three adjacent interface pointers. Keep one
    // entry for the allocation. Weak indexes must outlive the owning maps
    // below so final destruction can remove entries even at teardown.
    std::map<Va,std::weak_ptr<LibObj>> libs;
    std::map<Va,std::weak_ptr<InfoObj>> infos;
    std::map<Text,std::weak_ptr<LibObj>> cache;
    std::map<Va,std::shared_ptr<LibObj>> live_libs;
    std::map<Va,std::shared_ptr<InfoObj>> live_infos;
    std::map<Va,std::vector<Va>> owned_strings; // per returned FUNCDESC or VARDESC
    std::shared_ptr<Library> stdole;

    explicit TypeLibs(Automation& a) : owner(a),vm(a.vm_) {}

    // ---- object publication ------------------------------------------------

    // Guest vtables are created on first use, when guest memory is ready.
    void publish(Memory& m) {
        std::lock_guard lock(mutex);
        if (tables[0]) return;
        auto make=[&](const auto& slots) {
            const auto address=vm.allocate(8*slots.size(),true);
            if (!address) throw std::bad_alloc();
            m.write(address,slots.data(),8*slots.size());
            return address;
        };
        tables={make(lib_slots),make(clib_slots),make(lcomp_slots),
                make(info_slots),make(cinfo_slots),make(icomp_slots)};
    }
    Va table(int kind) const { return tables[std::size_t(kind)]; }

    // Libraries of the runtime's own objects; each keeps one reference.
    std::map<const Library*,std::shared_ptr<LibObj>> builtin;
    Va builtin_info(Memory& m,const std::shared_ptr<Library>& model,std::size_t index) {
        std::lock_guard lock(mutex);
        publish(m);
        auto& lib=builtin[model.get()];
        if (!lib) lib=make_lib(m,model,false);
        return view(m,lib,index,false)->self;
    }

    std::shared_ptr<LibObj> make_lib(Memory& m,std::shared_ptr<Library> model,bool writable) {
        auto lib=std::make_shared<LibObj>(*this);
        lib->model=std::move(model);
        lib->writable=writable;
        lib->self=vm.allocate(24,true);
        if (!lib->self) throw std::bad_alloc();
        m.write(lib->self,table(0));
        m.write(lib->self+8,table(1));
        m.write(lib->self+16,table(2));
        libs[lib->self]=lib;
        live_libs[lib->self]=lib;
        return lib;
    }

    // The same view of a typeinfo is one object while any reference lives.
    std::shared_ptr<InfoObj> view(Memory& m,const std::shared_ptr<LibObj>& lib,std::size_t index,bool iface) {
        auto& slot=lib->views[{index,iface}];
        if (auto existing=slot.lock()) {
            retain(existing);
            return existing;
        }
        auto info=std::make_shared<InfoObj>();
        info->lib=lib;
        info->index=index;
        info->iface=iface;
        info->self=vm.allocate(24,true);
        if (!info->self) throw std::bad_alloc();
        m.write(info->self,table(3));
        m.write(info->self+8,table(4));
        m.write(info->self+16,table(5));
        infos[info->self]=info;
        live_infos[info->self]=info;
        add_ref_lib(*lib); // a typeinfo keeps its library alive
        slot=info;
        return info;
    }
    void retain(const std::shared_ptr<InfoObj>& info) {
        if (!info->refs++) {
            live_infos[info->self]=info;
            add_ref_lib(*info->lib);
        }
    }

    Word add_ref_lib(LibObj& lib) {
        if (!lib.refs++) live_libs[lib.self]=live_libs_lookup(lib);
        return lib.refs;
    }
    std::shared_ptr<LibObj> live_libs_lookup(LibObj& lib) {
        const auto it=libs.find(lib.self);
        return it==libs.end() ? nullptr : it->second.lock();
    }
    Word release_lib(LibObj& lib) {
        if (!lib.refs) return 0;
        if (!--lib.refs) live_libs.erase(lib.self);
        return lib.refs;
    }
    Word release_info(InfoObj& info) {
        if (!info.refs) return 0;
        const auto left=--info.refs;
        if (!left) {
            auto lib=info.lib; // keep it alive while the typeinfo goes away
            live_infos.erase(info.self);
            release_lib(*lib);
        }
        return left;
    }

    // ---- model helpers -----------------------------------------------------

    static Info& raw(const InfoObj& o) { return *o.lib->model->infos.at(o.index); }
    static bool dual(const Info& i) { return i.kind==Dispatch && (i.flags&fdual); }

    struct Target { std::shared_ptr<LibObj> lib; std::size_t index; bool iface; };

    std::shared_ptr<Library> builtin_stdole();

    std::shared_ptr<LibObj> load_import(Memory& m,LibObj& from,std::size_t index) {
        if (from.imports.size()<from.model->imports.size()) from.imports.resize(from.model->imports.size());
        if (index>=from.imports.size()) return nullptr;
        if (from.imports[index]) return from.imports[index];
        const auto& imp=from.model->imports[index];
        std::shared_ptr<Library> model;
        if (imp.lib==libid_stdole) model=builtin_stdole();
        else {
            // A library imported by GUID must be registered, or sit next to
            // the importing file, or be one of ours already loaded.
            for (const auto& [key,weak] : cache)
                if (auto other=weak.lock(); other && other->model->guid==imp.lib) { from.imports[index]=other; return other; }
            if (auto path=registered_path(m,imp.lib,imp.major,imp.minor,imp.lcid)) model=load_file(m,*path,nullptr);
            if (!model && files && !from.model->path.empty()) {
                const auto dir=from.model->path.substr(0,from.model->path.find_last_of(u'\\')+1);
                try { model=load_file(m,dir+imp.file,nullptr); } catch (...) { model=nullptr; }
            }
        }
        if (!model) return nullptr;
        auto lib=make_lib(m,model,false);
        lib->refs=0;
        live_libs.erase(lib->self);
        from.imports[index]=lib;
        return lib;
    }

    std::optional<Target> resolve(Memory& m,const std::shared_ptr<LibObj>& lib,Word href,const InfoObj* self=nullptr) {
        if (href==0xfffffffe && self) {
            if (!dual(raw(*self))) return {};
            return Target{self->lib,self->index,!self->iface};
        }
        if (href==none) return {};
        if (imported(href)) {
            const auto index=import_index(href);
            auto other=load_import(m,*lib,index);
            if (!other) return {};
            const auto& imp=lib->model->imports[index];
            const auto& list=other->model->infos;
            if (imp.by_guid) {
                for (std::size_t i=0;i<list.size();++i)
                    if (list[i]->has_guid && list[i]->guid==imp.type) return Target{other,i,false};
                return {};
            }
            if (imp.index>=list.size()) return {};
            return Target{other,imp.index,false};
        }
        if (href%100 && (href&3)) return {};
        const auto index=href/100;
        if (index>=lib->model->infos.size()) return {};
        return Target{lib,index,false};
    }

    // The IDispatch HREFTYPE inside a library, importing stdole2 on demand.
    Word dispatch_href(LibObj& lib) {
        auto& model=*lib.model;
        if (model.dispatch!=none) return model.dispatch;
        if (&model==stdole.get()) return local_href(1);
        Import imp;
        imp.lib=libid_stdole;
        imp.major=2;
        imp.file=u"stdole2.tlb";
        imp.type=iid_dispatch;
        model.imports.push_back(imp);
        model.dispatch=import_href(model.imports.size()-1);
        return model.dispatch;
    }

    // Functions with dispatch semantics for the TKIND_DISPATCH view of a
    // dual interface, from the root of the inheritance chain.
    static Func dispatch_form(Func f) {
        f.funckind=4;
        if (f.result.vt==25) {
            if (!f.params.empty() && (f.params.back().flags&fretval) && f.params.back().type.inner) {
                f.result=*f.params.back().type.inner;
                f.params.pop_back();
            } else f.result=base(24);
        }
        return f;
    }
    void chain(Memory& m,const Target& t,std::vector<Func>& out,unsigned depth=0) {
        if (depth>32) return;
        const auto& info=*t.lib->model->infos.at(t.index);
        if (!info.impls.empty() && (info.kind==Interface || dual(info))) {
            if (auto parent=resolve(m,t.lib,info.impls[0].href)) chain(m,*parent,out,depth+1);
        }
        for (const auto& f : info.funcs) out.push_back(f);
    }

    struct Shown {
        Word kind{};
        Short vft{},flags{};
        std::vector<Func> funcs;
        std::vector<Impl> impls;
    };
    Shown show(Memory& m,const InfoObj& o) {
        const auto& info=raw(o);
        Shown s;
        s.kind=info.kind;
        s.vft=info.vft;
        s.flags=info.flags;
        if (dual(info) && !o.iface) {
            std::vector<Func> all;
            chain(m,Target{o.lib,o.index,false},all);
            for (auto& f : all) s.funcs.push_back(dispatch_form(f));
            s.vft=7*8;
            s.impls={Impl{dispatch_href(*o.lib),0,{}}};
            return s;
        }
        if (o.iface) s.kind=Interface;
        s.funcs=info.funcs;
        s.impls=info.impls;
        if (info.kind==Dispatch && s.impls.empty() && !o.iface) s.impls={Impl{dispatch_href(*o.lib),0,{}}};
        return s;
    }

    // Members visible to name and identifier lookup, including the base
    // interfaces of a vtable interface.
    std::vector<Func> visible(Memory& m,const InfoObj& o) {
        auto s=show(m,o);
        if (s.kind!=Interface) return s.funcs;
        std::vector<Func> all;
        chain(m,Target{o.lib,o.index,true},all);
        return all;
    }

    // ---- guest output helpers ---------------------------------------------

    Va bstr(Memory& m,const Text& text) {
        const auto b=owner.alloc_string(m,0,text.size()*2);
        if (!b) throw std::bad_alloc();
        if (!text.empty()) m.write(b,text.data(),text.size()*2);
        return b;
    }
    void out_bstr(Memory& m,Va out,const Text& text,bool present=true) {
        if (!out) return;
        m.write<Va>(out,present ? bstr(m,text) : 0);
    }
    // Write a model value as a VARIANT the caller owns.
    void out_variant(Memory& m,Va out,const Variant& v) {
        std::array<std::uint8_t,24> raw{};
        std::memcpy(raw.data(),&v.vt,2);
        if (v.vt==8) {
            const Va b=v.bits==1 && v.text.empty() ? 0 : bstr(m,v.text);
            std::memcpy(raw.data()+8,&b,8);
        } else std::memcpy(raw.data()+8,&v.bits,8);
        m.write(out,raw.data(),24);
    }
    Variant in_variant(Memory& m,Va at) {
        Variant v;
        v.vt=m.read<Short>(at);
        const auto payload=m.read<Va>(at+8);
        if (v.vt==8) {
            if (payload) {
                const auto bytes=m.read<Word>(payload-4);
                v.text.resize(bytes/2);
                if (bytes>=2) m.read(payload,v.text.data(),bytes&~1u);
            } else v.bits=1;
        } else if (v.vt==(0x4000|12)) return in_variant(m,payload);
        else v.bits=payload&(size_of(v.vt)>=8 ? ~Va{} : (Va{1}<<(8*size_of(v.vt)))-1);
        return v;
    }
    void variant_image(Memory& m,Arena& a,std::size_t at,const Variant& v,std::vector<Va>& strings) {
        a.put<Short>(at,v.vt);
        if (v.vt==8) {
            const Va b=v.bits==1 && v.text.empty() ? 0 : bstr(m,v.text);
            if (b) strings.push_back(b);
            a.put<Va>(at+8,b);
        } else a.put<std::uint64_t>(at+8,v.bits);
    }

    Word custom_out(Memory& m,const CustomData& data,Va guid,Va out) {
        if (!guid || !out) return invalid;
        const auto key=m.read<Guid>(guid);
        for (const auto& [g,v] : data) if (g==key) { out_variant(m,out,v); return ok; }
        m.write<Short>(out,0);
        return ok;
    }
    // CUSTDATA { DWORD cCustData; CUSTDATAITEM* prgCustData } with
    // CUSTDATAITEM { GUID; VARIANT } items the caller frees with ClearCustData.
    Word all_custom(Memory& m,const CustomData& data,Va out) {
        if (!out) return invalid;
        m.write<Word>(out,Word(data.size()));
        m.write<Va>(out+8,0);
        if (data.empty()) return ok;
        const auto items=vm.allocate(40*data.size(),true);
        if (!items) return no_memory;
        for (std::size_t i=0;i<data.size();++i) {
            m.write(items+40*i,data[i].first);
            out_variant(m,items+40*i+16,data[i].second);
        }
        m.write<Va>(out+8,items);
        return ok;
    }
    void set_custom(CustomData& data,const Guid& g,const Variant& v) {
        for (auto& [key,value] : data) if (key==g) { value=v; return; }
        data.emplace_back(g,v);
    }

    // FUNCDESC (88 bytes) with ELEMDESC parameters (32 bytes each).
    Va funcdesc(Memory& m,const Func& f) {
        Arena a;
        std::vector<Va> strings;
        const auto fd=a.alloc(88);
        a.put<Long>(fd,f.memid);
        const auto n=f.params.size();
        if (n) {
            const auto params=a.alloc(32*n);
            a.ptr(fd+16,params);
            for (std::size_t i=0;i<n;++i) {
                const auto& p=f.params[i];
                const auto e=params+32*i;
                typedesc(a,e,p.type);
                a.put<Short>(e+24,p.flags);
                if ((p.flags&fhasdefault) && p.fallback) {
                    const auto ex=a.alloc(32);
                    a.ptr(e+16,ex);
                    a.put<Word>(ex,32);
                    variant_image(m,a,ex+8,*p.fallback,strings);
                }
            }
        }
        a.put<Word>(fd+24,f.funckind);
        a.put<Word>(fd+28,f.invkind);
        a.put<Word>(fd+32,f.callconv);
        a.put<std::int16_t>(fd+36,std::int16_t(n));
        a.put<std::int16_t>(fd+38,f.optional);
        a.put<std::int16_t>(fd+40,f.vft);
        typedesc(a,fd+48,f.result);
        a.put<Short>(fd+80,f.flags);
        const auto address=a.commit(m,vm);
        if (!strings.empty()) owned_strings[address]=std::move(strings);
        return address;
    }
    // VARDESC (64 bytes).
    Va vardesc(Memory& m,const Var& v) {
        Arena a;
        std::vector<Va> strings;
        const auto vd=a.alloc(64);
        a.put<Long>(vd,v.memid);
        if (v.kind==2) {
            const auto value=a.alloc(24);
            a.ptr(vd+16,value);
            variant_image(m,a,value,v.value,strings);
        } else a.put<Word>(vd+16,v.offset);
        typedesc(a,vd+24,v.type);
        a.put<Short>(vd+56,v.flags);
        a.put<Word>(vd+60,v.kind);
        const auto address=a.commit(m,vm);
        if (!strings.empty()) owned_strings[address]=std::move(strings);
        return address;
    }
    void release_desc(Memory& m,Va address) {
        if (!address) return;
        if (auto it=owned_strings.find(address);it!=owned_strings.end()) {
            for (const auto b : it->second) owner.free_string(m,b);
            owned_strings.erase(it);
        }
        vm.release(address);
    }

    // ---- loading ----------------------------------------------------------

    static std::optional<std::span<const std::uint8_t>> pe_typelib(std::span<const std::uint8_t> d,unsigned id) {
        auto u16=[&](std::size_t at) -> std::uint32_t {
            if (at+2>d.size()) throw FormatError{};
            return std::uint32_t(d[at]|(d[at+1]<<8));
        };
        auto u32=[&](std::size_t at) -> std::uint32_t {
            if (at+4>d.size()) throw FormatError{};
            std::uint32_t v;
            std::memcpy(&v,d.data()+at,4);
            return v;
        };
        const auto pe=u32(0x3c);
        if (u32(pe)!=0x4550) return {};
        const auto sections=u16(pe+6),optional=u16(pe+20);
        const auto opt=pe+24;
        const auto magic=u16(opt);
        const auto dirs=opt+(magic==0x20b ? 112 : 96);
        const auto rsrc=u32(dirs+16);
        if (!rsrc) return {};
        const auto table=opt+optional;
        auto offset=[&](std::uint32_t rva) -> std::size_t {
            for (unsigned i=0;i<sections;++i) {
                const auto s=table+40*i;
                const auto va=u32(s+12),size=std::max(u32(s+8),u32(s+16)),raw=u32(s+20);
                if (rva>=va && rva<va+size) return raw+(rva-va);
            }
            throw FormatError{};
        };
        const auto root=offset(rsrc);
        auto entries=[&](std::size_t dir) {
            std::vector<std::pair<std::uint32_t,std::uint32_t>> list;
            const auto count=u16(dir+12)+u16(dir+14);
            for (unsigned i=0;i<count && i<4096;++i) list.emplace_back(u32(dir+16+8*i),u32(dir+20+8*i));
            return list;
        };
        auto named=[&](std::uint32_t name,std::u16string_view want) {
            if (!(name&0x80000000u)) return false;
            const auto at=root+(name&0x7fffffff);
            const auto length=u16(at);
            if (length!=want.size()) return false;
            for (unsigned i=0;i<length;++i) {
                auto ch=char16_t(u16(at+2+2*i));
                if (ch>='a' && ch<='z') ch-=32;
                if (ch!=want[i]) return false;
            }
            return true;
        };
        for (const auto& [type,next] : entries(root)) {
            if (!named(type,u"TYPELIB") || !(next&0x80000000u)) continue;
            for (const auto& [name,lang] : entries(root+(next&0x7fffffff))) {
                if ((name&0x80000000u) || name!=id || !(lang&0x80000000u)) continue;
                const auto langs=entries(root+(lang&0x7fffffff));
                if (langs.empty() || (langs[0].second&0x80000000u)) continue;
                const auto data=root+langs[0].second;
                const std::size_t at=offset(u32(data)),size=u32(data+4);
                if (at+size>d.size()) throw FormatError{};
                return d.subspan(at,size);
            }
        }
        return {};
    }

    std::vector<std::uint8_t> read_file(const Text& path) {
        const auto file=files->open(path,0x80000000u,7,3);
        std::vector<std::uint8_t> data(std::size_t(std::min<std::uint64_t>(file->size(),256u<<20)));
        std::size_t done=0;
        while (done<data.size()) {
            const auto n=file->read_at(data.data()+done,data.size()-done,done);
            if (!n) break;
            done+=n;
        }
        data.resize(done);
        return data;
    }

    static Text lower(Text text) {
        for (auto& ch : text) if (ch>='A' && ch<='Z') ch+=32;
        return text;
    }

    // Load a typelib file, a module with a TYPELIB resource (optionally
    // "path\N" for resource N), or the built-in standard OLE library.
    std::shared_ptr<Library> load_file(Memory&,const Text& name,Text* resolved) {
        auto leaf=lower(name.substr(name.find_last_of(u"\\/")+1));
        if (leaf==u"stdole2.tlb" || leaf==u"stdole32.tlb") {
            if (resolved) *resolved=u"C:\\Windows\\System32\\stdole2.tlb";
            return builtin_stdole();
        }
        if (!files) return nullptr;
        unsigned resource=1;
        std::vector<Text> candidates;
        Text path=name;
        auto exists=[&](const Text& p) {
            try { return !(files->info(p).attributes&0x10); }
            catch (const FileError&) { return false; }
        };
        auto locate=[&](const Text& p) -> std::optional<Text> {
            const bool rooted=p.size()>2 && (p[1]==u':' || (p[0]==u'\\' && p[1]==u'\\'));
            if (rooted || p.find_first_of(u"\\/")!=p.npos) {
                try {
                    const auto full=files->absolute(p);
                    if (exists(full)) return full;
                } catch (const FileError&) { /* not a prefix path */ }
                return {};
            }
            for (const Text& dir : {files->current_directory(),Text(u"C:\\Windows\\System32"),Text(u"C:\\Windows")}) {
                auto full=dir;
                if (!full.ends_with(u'\\')) full+=u'\\';
                full+=p;
                if (exists(full)) return full;
            }
            return {};
        };
        auto found=locate(path);
        std::optional<std::filesystem::path> host;
        auto outside=[&](const Text& p) {
            if (!host_image) return false;
            host=host_image(p);
            if (host) found=p;
            return bool(host);
        };
        if (!found) outside(path);
        if (!found) {
            const auto slash=path.find_last_of(u'\\');
            if (slash!=path.npos && slash+1<path.size() &&
                std::all_of(path.begin()+Long(slash)+1,path.end(),[](char16_t ch) { return ch>=u'0' && ch<=u'9'; })) {
                resource=0;
                for (auto ch : path.substr(slash+1)) resource=resource*10+unsigned(ch-u'0');
                found=locate(path.substr(0,slash));
                if (!found) outside(path.substr(0,slash));
            }
        }
        if (!found) return nullptr;
        std::vector<std::uint8_t> data;
        if (host) {
            std::ifstream in(*host,std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(in),{});
        } else data=read_file(*found);
        std::span<const std::uint8_t> view(data);
        if (data.size()>=2 && data[0]=='M' && data[1]=='Z') {
            const auto res=pe_typelib(view,resource);
            if (!res) return nullptr;
            view=*res;
        }
        if (view.size()<4 || std::memcmp(view.data(),"MSFT",4)) return nullptr; // SLTG is not read yet
        auto model=read_msft(view);
        model->path=*found;
        if (resolved) *resolved=*found;
        return model;
    }

    // ---- registry ---------------------------------------------------------

    struct Scratch {
        VirtualMemory& vm;
        Va base{};
        std::size_t used{};
        explicit Scratch(VirtualMemory& v) : vm(v),base(v.allocate(8192,true)) { if (!base) throw std::bad_alloc(); }
        ~Scratch() { vm.release(base); }
        Va text(Memory& m,const Text& t) {
            const auto at=base+used;
            m.write(at,t.data(),t.size()*2);
            m.write<char16_t>(at+t.size()*2,0);
            used+=(t.size()*2+2+7)&~std::size_t(7);
            return at;
        }
        Va space(std::size_t n) { const auto at=base+used; used+=(n+7)&~std::size_t(7); return at; }
    };
    Va reg(Memory& m,std::string_view api,std::initializer_list<Va> args) {
        std::vector<Va> list(args);
        Call call(m,list);
        return registry->dispatch(api,call).value_or(2);
    }
    // Set a string value under HKCR\path, creating the key.
    void reg_set(Memory& m,const Text& path,const Text& name,const Text& value) {
        Scratch s(vm);
        const auto key=s.space(8);
        if (reg(m,"RegCreateKeyExW",{0x80000000u,s.text(m,path),0,0,0,0x20006,0,key,0})) return;
        const auto handle=m.read<Va>(key);
        reg(m,"RegSetValueExW",{handle,name.empty() ? 0 : s.text(m,name),0,1,s.text(m,value),(value.size()+1)*2});
        reg(m,"RegCloseKey",{handle});
    }
    std::optional<Text> reg_get(Memory& m,const Text& path) {
        Scratch s(vm);
        const auto key=s.space(8);
        if (reg(m,"RegOpenKeyExW",{0x80000000u,s.text(m,path),0,0x20019,key})) return {};
        const auto handle=m.read<Va>(key);
        const auto size=s.space(8),data=s.space(2048);
        m.write<Word>(size,2040);
        const auto status=reg(m,"RegQueryValueExW",{handle,0,0,0,data,size});
        reg(m,"RegCloseKey",{handle});
        if (status) return {};
        const auto bytes=m.read<Word>(size);
        Text value(bytes/2,u'\0');
        if (bytes>=2) m.read(data,value.data(),bytes&~1u);
        while (!value.empty() && !value.back()) value.pop_back();
        return value;
    }
    std::vector<Text> reg_keys(Memory& m,const Text& path) {
        std::vector<Text> names;
        Scratch s(vm);
        const auto key=s.space(8);
        if (reg(m,"RegOpenKeyExW",{0x80000000u,s.text(m,path),0,0x20019,key})) return names;
        const auto handle=m.read<Va>(key);
        const auto length=s.space(8),buffer=s.space(1024);
        for (Va i=0;i<4096;++i) {
            m.write<Word>(length,500);
            if (reg(m,"RegEnumKeyExW",{handle,i,buffer,length,0,0,0,0})) break;
            Text name(m.read<Word>(length),u'\0');
            if (!name.empty()) m.read(buffer,name.data(),name.size()*2);
            names.push_back(name);
        }
        reg(m,"RegCloseKey",{handle});
        return names;
    }
    void reg_delete(Memory& m,const Text& path) {
        Scratch s(vm);
        reg(m,"RegDeleteTreeW",{0x80000000u,s.text(m,path)});
        reg(m,"RegDeleteKeyW",{0x80000000u,s.text(m,path)});
    }

    static Text hex(Word v,bool upper=false) {
        constexpr char16_t lo[]=u"0123456789abcdef",hi[]=u"0123456789ABCDEF";
        Text t;
        do { t.insert(t.begin(),(upper ? hi : lo)[v&15]); v>>=4; } while (v);
        return t;
    }
    static Text dec(Word v) {
        Text t;
        do { t.insert(t.begin(),char16_t(u'0'+v%10)); v/=10; } while (v);
        return t;
    }
    static std::optional<std::pair<Word,Word>> version(const Text& t) {
        const auto dot=t.find(u'.');
        if (dot==t.npos) return {};
        Word a=0,b=0;
        for (std::size_t i=0;i<dot;++i) { if (t[i]<u'0' || t[i]>u'9') return {}; a=a*10+Word(t[i]-u'0'); }
        for (std::size_t i=dot+1;i<t.size();++i) {
            const auto ch=t[i];
            if (ch>=u'0' && ch<=u'9') b=b*16+Word(ch-u'0');
            else if (ch>=u'a' && ch<=u'f') b=b*16+Word(ch-u'a'+10);
            else if (ch>=u'A' && ch<=u'F') b=b*16+Word(ch-u'A'+10);
            else return {};
        }
        return std::make_pair(a,b);
    }

    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-querypathofregtypelib
    // The best version shares the major number and has the highest minor
    // number at least as high as requested.
    std::optional<Text> registered_path(Memory& m,const Guid& lib,Word major,Word minor,Word lcid) {
        if (!registry) return {};
        const auto root=u"TypeLib\\"+guid_text(lib);
        Text best;
        Word best_minor=0;
        bool found=false;
        for (const auto& key : reg_keys(m,root)) {
            const auto v=version(key);
            if (!v || v->first!=major || v->second<minor) continue;
            if (!found || v->second>best_minor) { best=key; best_minor=v->second; found=true; }
        }
        if (!found) return {};
        const auto base_key=root+u"\\"+best+u"\\";
        std::vector<Text> ids{hex(lcid),hex(lcid&0x3ff),u"0"};
        for (const auto& key : reg_keys(m,root+u"\\"+best)) ids.push_back(key); // any locale last
        for (const auto& id : ids) {
            for (const auto* platform : {u"win64",u"win32"}) {
                if (auto path=reg_get(m,base_key+id+u"\\"+platform)) return path;
            }
        }
        return {};
    }

    Word register_lib(Memory& m,const Library& lib,const Text& path,const Text& helpdir) {
        if (!registry) return access_denied;
        const auto key=u"TypeLib\\"+guid_text(lib.guid)+u"\\"+dec(lib.major)+u"."+hex(lib.minor);
        reg_set(m,key,u"",lib.doc.empty() ? lib.name : lib.doc);
        reg_set(m,key+u"\\FLAGS",u"",dec(lib.flags));
        Text dir=helpdir;
        if (dir.empty()) dir=path.substr(0,path.find_last_of(u'\\'));
        reg_set(m,key+u"\\HELPDIR",u"",dir);
        reg_set(m,key+u"\\"+hex(lib.lcid)+u"\\"+(lib.syskind==3 ? u"win64" : u"win32"),u"",path);
        for (const auto& info : lib.infos) {
            const bool automation=info->kind==Dispatch ||
                                  (info->kind==Interface && (info->flags&(foleautomation|fdual)));
            if (!automation || !info->has_guid) continue;
            const auto iface=u"Interface\\"+guid_text(info->guid);
            reg_set(m,iface,u"",info->name);
            const auto proxy=guid_text(info->kind==Dispatch && !(info->flags&fdual) ? psdispatch : psoa_interface);
            reg_set(m,iface+u"\\ProxyStubClsid",u"",proxy);
            reg_set(m,iface+u"\\ProxyStubClsid32",u"",proxy);
            reg_set(m,iface+u"\\TypeLib",u"",guid_text(lib.guid));
            reg_set(m,iface+u"\\TypeLib",u"Version",dec(lib.major)+u"."+hex(lib.minor));
        }
        return ok;
    }

    // ---- interface methods -------------------------------------------------

    template<class T>
    std::shared_ptr<T> find(const std::map<Va,std::weak_ptr<T>>& table,Va self,int& iface) {
        auto it=table.upper_bound(self);
        if (it==table.begin()) return nullptr;
        const auto offset=self-(--it)->first;
        if (offset>=24 || offset%8) return nullptr;
        iface=int(offset/8); // ITypeLib2/ITypeInfo2, creation interface, ITypeComp
        return it->second.lock();
    }

    Word query(Memory& m,Va self,Va iid,Va out,bool library,bool writable) {
        if (!out) return bad_pointer;
        m.write<Va>(out,0);
        if (!iid) return invalid;
        const auto id=m.read<Guid>(iid);
        int slot=-1;
        if (id==iid_unknown) slot=0;
        else if (library) {
            if (id==iid_typelib || id==iid_typelib2) slot=0;
            else if (writable && (id==iid_createtypelib || id==iid_createtypelib2)) slot=1;
        } else {
            if (id==iid_typeinfo || id==iid_typeinfo2) slot=0;
            else if (writable && (id==iid_createtypeinfo || id==iid_createtypeinfo2)) slot=1;
            else if (id==iid_typecomp) slot=2;
        }
        if (library && id==iid_typecomp) slot=2;
        if (slot<0) return no_interface;
        m.write(out,self+8*Va(slot));
        return ok;
    }

    Word lib_call(Call& c,const std::shared_ptr<LibObj>& lib,int iface,unsigned slot);
    Word lib_comp(Call& c,const std::shared_ptr<LibObj>& lib,unsigned slot);
    Word create_lib_call(Call& c,const std::shared_ptr<LibObj>& lib,unsigned slot);
    Word info_call(Call& c,const std::shared_ptr<InfoObj>& info,unsigned slot,Va teb);
    Word info_comp(Call& c,const std::shared_ptr<InfoObj>& info,unsigned slot);
    Word create_info_call(Call& c,const std::shared_ptr<InfoObj>& info,unsigned slot);
    Word invoke(Call& c,const std::shared_ptr<InfoObj>& info,Va teb);
    void layout(Memory& m,const std::shared_ptr<LibObj>& lib,std::size_t index,unsigned depth=0);
    std::pair<Word,Word> type_size(Memory& m,const std::shared_ptr<LibObj>& lib,const Type& t,unsigned depth);

    Word give_info(Memory& m,const std::shared_ptr<LibObj>& lib,std::size_t index,bool iface,Va out) {
        if (!out) return invalid;
        auto info=view(m,lib,index,iface);
        m.write(out,info->self);
        return ok;
    }
    Word give_target(Memory& m,const Target& t,Va out) { return give_info(m,t.lib,t.index,t.iface,out); }
    Word give_lib(Memory& m,const std::shared_ptr<LibObj>& lib,Va out) {
        if (!out) return invalid;
        if (!lib->refs++) live_libs[lib->self]=lib;
        m.write(out,lib->self);
        return ok;
    }

    Va call(std::string_view name,Call& c,Va teb);
    Word api(std::string_view name,Call& c);
};

Automation::TypeLibs::LibObj::~LibObj() {
    if (!self) return;
    owner.libs.erase(self);
    // Reloading a path can replace the entry while an old view is live.
    const auto it=owner.cache.find(key);
    if (it!=owner.cache.end() && it->second.expired()) owner.cache.erase(it);
    owner.vm.release(self);
}

Automation::TypeLibs::InfoObj::~InfoObj() {
    if (!self || !lib) return;
    lib->owner.infos.erase(self);
    lib->views.erase({index,iface});
    lib->owner.vm.release(self);
}

// The standard OLE library (stdole2.tlb), built from the public IUnknown,
// IDispatch and IEnumVARIANT definitions on Microsoft Learn.
std::shared_ptr<Library> Automation::TypeLibs::builtin_stdole() {
    if (stdole) return stdole;
    auto lib=std::make_shared<Library>();
    lib->guid=libid_stdole;
    lib->major=2;
    lib->name=u"stdole";
    lib->has_name=true;
    lib->doc=u"OLE Automation";
    lib->has_doc=true;
    lib->path=u"C:\\Windows\\System32\\stdole2.tlb";
    auto param=[](const char16_t* name,Type type,Short flags) {
        Param p;
        p.name=name;
        p.named=true;
        p.type=std::move(type);
        p.flags=flags;
        return p;
    };
    auto method=[](const char16_t* name,Long memid,Short vft,Type result,std::vector<Param> params,Short flags=1) {
        Func f;
        f.name=name;
        f.memid=memid;
        f.vft=std::int16_t(vft);
        f.result=std::move(result);
        f.params=std::move(params);
        f.flags=flags;
        return f;
    };
    auto record=[](const char16_t* name,Word size,Short align,std::vector<std::pair<const char16_t*,Type>> fields,
                   std::vector<Word> offsets) {
        auto info=std::make_shared<Info>();
        info->kind=Record;
        info->name=name;
        info->size=size;
        info->align=align;
        for (std::size_t i=0;i<fields.size();++i) {
            Var v;
            v.name=fields[i].first;
            v.type=fields[i].second;
            v.memid=Long(0x40000000+i);
            v.offset=offsets[i];
            info->vars.push_back(std::move(v));
        }
        return info;
    };
    const Word guid_href=local_href(2),params_href=local_href(3),excep_href=local_href(4),enum_href=local_href(5);
    auto unknown=std::make_shared<Info>();
    unknown->kind=Interface;
    unknown->name=u"IUnknown";
    unknown->has_guid=true;
    unknown->guid=iid_unknown;
    unknown->flags=0x10; // hidden
    unknown->align=8;
    unknown->size=8;
    unknown->vft=24;
    unknown->funcs={
        method(u"QueryInterface",0x60000000,0,base(25),
               {param(u"riid",pointer_to(user(guid_href)),fin),param(u"ppvObj",pointer_to(pointer_to(base(24))),fout)}),
        method(u"AddRef",0x60000001,8,base(19),{}),
        method(u"Release",0x60000002,16,base(19),{})};
    auto dispatch=std::make_shared<Info>();
    dispatch->kind=Interface;
    dispatch->name=u"IDispatch";
    dispatch->has_guid=true;
    dispatch->guid=iid_dispatch;
    dispatch->flags=0x10;
    dispatch->align=8;
    dispatch->size=8;
    dispatch->vft=56;
    dispatch->impls={Impl{local_href(0),0,{}}};
    dispatch->funcs={
        method(u"GetTypeInfoCount",0x60010000,24,base(25),{param(u"pctinfo",pointer_to(base(23)),fout)}),
        method(u"GetTypeInfo",0x60010001,32,base(25),
               {param(u"itinfo",base(23),fin),param(u"lcid",base(19),fin),
                param(u"pptinfo",pointer_to(pointer_to(base(24))),fout)}),
        method(u"GetIDsOfNames",0x60010002,40,base(25),
               {param(u"riid",pointer_to(user(guid_href)),fin),param(u"rgszNames",pointer_to(pointer_to(base(16))),fin),
                param(u"cNames",base(23),fin),param(u"lcid",base(19),fin),param(u"rgdispid",pointer_to(base(3)),fout)}),
        method(u"Invoke",0x60010003,48,base(25),
               {param(u"dispidMember",base(3),fin),param(u"riid",pointer_to(user(guid_href)),fin),
                param(u"lcid",base(19),fin),param(u"wFlags",base(18),fin),
                param(u"pdispparams",pointer_to(user(params_href)),fin),param(u"pvarResult",pointer_to(base(12)),fout),
                param(u"pexcepinfo",pointer_to(user(excep_href)),fout),param(u"puArgErr",pointer_to(base(23)),fout)})};
    Type data4;
    data4.vt=28;
    data4.inner=std::make_shared<Type>(base(17));
    data4.bounds={{8,0}};
    auto guid=record(u"GUID",16,4,{{u"Data1",base(19)},{u"Data2",base(18)},{u"Data3",base(18)},{u"Data4",data4}},
                     {0,4,6,8});
    auto params=record(u"DISPPARAMS",24,8,
                       {{u"rgvarg",pointer_to(base(12))},{u"rgdispidNamedArgs",pointer_to(base(3))},
                        {u"cArgs",base(23)},{u"cNamedArgs",base(23)}},{0,8,16,20});
    auto excep=record(u"EXCEPINFO",64,8,
                      {{u"wCode",base(18)},{u"wReserved",base(18)},{u"bstrSource",base(8)},
                       {u"bstrDescription",base(8)},{u"bstrHelpFile",base(8)},{u"dwHelpContext",base(19)},
                       {u"pvReserved",pointer_to(base(24))},{u"pfnDeferredFillIn",pointer_to(base(24))},
                       {u"scode",base(10)}},{0,2,8,16,24,32,40,48,56});
    auto enumeration=std::make_shared<Info>();
    enumeration->kind=Interface;
    enumeration->name=u"IEnumVARIANT";
    enumeration->has_guid=true;
    enumeration->guid=iid_enumvariant;
    enumeration->flags=0x10;
    enumeration->align=8;
    enumeration->size=8;
    enumeration->vft=56;
    enumeration->impls={Impl{local_href(0),0,{}}};
    enumeration->funcs={
        method(u"Next",0x60010000,24,base(25),
               {param(u"celt",base(19),fin),param(u"rgvar",pointer_to(base(12)),fin),
                param(u"pceltFetched",pointer_to(base(19)),fout)},0),
        method(u"Skip",0x60010001,32,base(25),{param(u"celt",base(19),fin)},0),
        method(u"Reset",0x60010002,40,base(25),{},0),
        method(u"Clone",0x60010003,48,base(25),{param(u"ppenum",pointer_to(pointer_to(user(enum_href))),fout)},0)};
    // StdFunctions: LoadPicture and SavePicture, exported by oleaut32.
    auto functions=std::make_shared<Info>();
    functions->kind=Module;
    functions->name=u"StdFunctions";
    functions->dll=u"oleaut32.dll";
    functions->size=2;
    {
        Func load=method(u"LoadPicture",0x60000000,0,pointer_to(user(local_href(6))),
                         {param(u"filename",base(12),fin|fopt),param(u"widthDesired",base(3),fin|fopt),
                          param(u"heightDesired",base(3),fin|fopt),param(u"flags",base(3),fin|fopt)},0);
        load.funckind=3;
        load.callconv=4;
        load.has_entry=true;
        load.entry=u"OleLoadPictureFileEx";
        Func save=method(u"SavePicture",0x60000001,8,base(24),
                         {param(u"Picture",pointer_to(user(local_href(6))),fin),param(u"filename",base(8),fin)},0);
        save.funckind=3;
        save.callconv=4;
        save.has_entry=true;
        save.entry=u"OleSavePictureFile";
        functions->funcs={load,save};
    }
    // IPictureDisp, the dispinterface LoadPicture returns.
    auto picture=std::make_shared<Info>();
    picture->kind=Dispatch;
    picture->name=u"Picture";
    picture->has_guid=true;
    picture->guid=make_guid(0x7bf80981,0xbf32,0x101a,{0x8b,0xbb,0,0xaa,0,0x30,0x0c,0xab});
    picture->flags=fdispatchable;
    picture->align=8;
    picture->size=8;
    picture->vft=56;
    auto tristate=std::make_shared<Info>();
    tristate->kind=Enum;
    tristate->name=u"OLE_TRISTATE";
    tristate->size=4;
    tristate->align=4;
    {
        const char16_t* names[]{u"Unchecked",u"Checked",u"Gray"};
        for (int i=0;i<3;++i) {
            Var v;
            v.name=names[i];
            v.memid=Long(0x40000000+i);
            v.kind=2;
            v.type=base(3);
            v.value.vt=3;
            v.value.bits=std::uint64_t(i);
            tristate->vars.push_back(std::move(v));
        }
    }
    auto color=std::make_shared<Info>();
    color->kind=Alias;
    color->name=u"OLE_COLOR";
    color->has_guid=true;
    color->guid=make_guid(0x66504301,0xbe0f,0x101a,{0x8b,0xbb,0,0xaa,0,0x30,0x0c,0xab});
    color->alias=base(19);
    color->size=4;
    color->align=4;
    auto std_picture=std::make_shared<Info>();
    std_picture->kind=Coclass;
    std_picture->name=u"StdPicture";
    std_picture->has_guid=true;
    std_picture->guid=make_guid(0x0be35204,0x8f91,0x11ce,{0x9d,0xe3,0,0xaa,0,0x4b,0xb8,0x51});
    std_picture->flags=2; // TYPEFLAG_FCANCREATE
    std_picture->align=8;
    std_picture->impls={Impl{local_href(6),1,{}}};
    lib->infos={unknown,dispatch,guid,params,excep,enumeration,picture,functions,tristate,color,std_picture};
    lib->dispatch=local_href(1);
    stdole=lib;
    return lib;
}

// ---- ITypeLib2 ----------------------------------------------------------------

Word Automation::TypeLibs::lib_call(Call& c,const std::shared_ptr<LibObj>& lib,int iface,unsigned slot) {
    auto& m=c.memory;
    auto& model=*lib->model;
    if (slot==0) {
        if (const auto status=query(m,lib->self,c.arg(1),c.arg(2),true,lib->writable)) return status;
        add_ref_lib(*lib);
        return ok;
    }
    if (slot==1) return add_ref_lib(*lib);
    if (slot==2) return release_lib(*lib);
    if (iface==1) return create_lib_call(c,lib,slot);
    const auto count=model.infos.size();
    switch (slot) {
    case 3: return Word(count); // GetTypeInfoCount
    case 4: { // GetTypeInfo(index, info*)
        if (!c.arg(2)) return invalid;
        m.write<Va>(c.arg(2),0);
        if (Word(c.arg(1))>=count) return element_not_found;
        return give_info(m,lib,Word(c.arg(1)),false,c.arg(2));
    }
    case 5: { // GetTypeInfoType(index, kind*)
        if (!c.arg(2)) return invalid;
        if (Word(c.arg(1))>=count) return element_not_found;
        m.write<Word>(c.arg(2),model.infos[Word(c.arg(1))]->kind);
        return ok;
    }
    case 6: { // GetTypeInfoOfGuid(guid, info*)
        if (!c.arg(1) || !c.arg(2)) return invalid;
        m.write<Va>(c.arg(2),0);
        const auto g=m.read<Guid>(c.arg(1));
        for (std::size_t i=0;i<count;++i)
            if (model.infos[i]->has_guid && model.infos[i]->guid==g) return give_info(m,lib,i,false,c.arg(2));
        return element_not_found;
    }
    case 7: { // GetLibAttr(TLIBATTR**)
        if (!c.arg(1)) return invalid;
        const auto attr=vm.allocate(32,true);
        if (!attr) return no_memory;
        m.write(attr,model.guid);
        m.write<Word>(attr+16,model.lcid);
        m.write<Word>(attr+20,model.syskind);
        m.write<Short>(attr+24,model.major);
        m.write<Short>(attr+26,model.minor);
        m.write<Short>(attr+28,model.flags);
        m.write<Va>(c.arg(1),attr);
        return ok;
    }
    case 8: // GetTypeComp
        if (!c.arg(1)) return invalid;
        add_ref_lib(*lib);
        m.write<Va>(c.arg(1),lib->self+16);
        return ok;
    case 9: { // GetDocumentation(index, name*, doc*, context*, helpfile*)
        const auto index=Long(c.arg(1));
        if (index<-1 || (index>=0 && std::size_t(index)>=count)) return element_not_found;
        if (index==-1) {
            out_bstr(m,c.arg(2),model.name,model.has_name || !model.name.empty());
            out_bstr(m,c.arg(3),model.doc,model.has_doc || !model.doc.empty());
            if (c.arg(4)) m.write<Word>(c.arg(4),model.help);
        } else {
            const auto& info=*model.infos[std::size_t(index)];
            out_bstr(m,c.arg(2),info.name);
            out_bstr(m,c.arg(3),info.doc,!info.doc.empty());
            if (c.arg(4)) m.write<Word>(c.arg(4),info.help);
        }
        out_bstr(m,c.arg(5),model.helpfile,model.has_helpfile || !model.helpfile.empty());
        return ok;
    }
    case 10: case 11: { // IsName(name, hash, BOOL*), FindName(name, hash, infos*, memids*, found*)
        if (!c.arg(1)) return invalid;
        const auto text=c.wide(c.arg(1));
        const auto key=fold_case(text);
        std::vector<std::pair<std::size_t,Long>> hits;
        Text canonical;
        for (std::size_t i=0;i<count;++i) {
            const auto& info=*model.infos[i];
            if (fold_case(info.name)==key) { hits.emplace_back(i,member_nil); if (canonical.empty()) canonical=info.name; }
            for (const auto& f : info.funcs) {
                if (fold_case(f.name)==key) { hits.emplace_back(i,f.memid); if (canonical.empty()) canonical=f.name; }
                if (slot==10) for (const auto& p : f.params)
                    if (p.named && fold_case(p.name)==key && canonical.empty()) canonical=p.name;
            }
            for (const auto& v : info.vars)
                if (fold_case(v.name)==key) { hits.emplace_back(i,v.memid); if (canonical.empty()) canonical=v.name; }
        }
        if (slot==10) {
            if (!c.arg(3)) return invalid;
            m.write<Long>(c.arg(3),canonical.empty() ? 0 : 1);
            if (!canonical.empty()) m.write(c.arg(1),canonical.data(),canonical.size()*2);
            return ok;
        }
        const auto infos_out=c.arg(3),ids=c.arg(4),found=c.arg(5);
        if (!found || !infos_out || !ids) return invalid;
        const auto want=m.read<Short>(found);
        Short n=0;
        for (const auto& [index,memid] : hits) {
            if (n>=want) break;
            const auto slot_address=infos_out+8*n;
            if (const auto status=give_info(m,lib,index,false,slot_address)) return status;
            m.write<Long>(ids+4*n,memid);
            ++n;
        }
        m.write<Short>(found,n);
        if (n && !canonical.empty()) m.write(c.arg(1),canonical.data(),canonical.size()*2);
        return ok;
    }
    case 12: vm.release(c.arg(1)); return ok; // ReleaseTLibAttr
    case 13: return custom_out(m,model.custom,c.arg(1),c.arg(2)); // GetCustData
    case 14: { // GetLibStatistics(unique names*, chars*)
        std::set<Text> names;
        for (const auto& info : model.infos) {
            names.insert(fold_case(info->name));
            for (const auto& f : info->funcs) {
                names.insert(fold_case(f.name));
                for (const auto& p : f.params) if (p.named) names.insert(fold_case(p.name));
            }
            for (const auto& v : info->vars) names.insert(fold_case(v.name));
        }
        Word chars=0;
        for (const auto& n : names) chars+=Word(n.size());
        if (c.arg(1)) m.write<Word>(c.arg(1),Word(names.size()));
        if (c.arg(2)) m.write<Word>(c.arg(2),chars);
        return ok;
    }
    case 15: { // GetDocumentation2(index, lcid, help string*, context*, dll*)
        const auto index=Long(c.arg(1));
        if (index<-1 || (index>=0 && std::size_t(index)>=count)) return element_not_found;
        if (index==-1) {
            out_bstr(m,c.arg(3),model.doc,model.has_doc || !model.doc.empty());
            if (c.arg(4)) m.write<Word>(c.arg(4),model.help_string_context);
        } else {
            const auto& info=*model.infos[std::size_t(index)];
            out_bstr(m,c.arg(3),info.doc,!info.doc.empty());
            if (c.arg(4)) m.write<Word>(c.arg(4),info.help_string_context);
        }
        out_bstr(m,c.arg(5),model.helpdll,!model.helpdll.empty());
        return ok;
    }
    case 16: return all_custom(m,model.custom,c.arg(1)); // GetAllCustData
    default: return not_implemented;
    }
}

// ITypeComp on a library: types by name, then members of enums and modules.
Word Automation::TypeLibs::lib_comp(Call& c,const std::shared_ptr<LibObj>& lib,unsigned slot) {
    auto& m=c.memory;
    auto& model=*lib->model;
    if (slot==0) {
        if (const auto status=query(m,lib->self,c.arg(1),c.arg(2),true,lib->writable)) return status;
        add_ref_lib(*lib);
        return ok;
    }
    if (slot==1) return add_ref_lib(*lib);
    if (slot==2) return release_lib(*lib);
    if (!c.arg(1)) return invalid;
    const auto key=fold_case(c.wide(c.arg(1)));
    if (slot==3) { // Bind(name, hash, flags, info*, desckind*, bindptr*)
        const auto flags=Word(c.arg(3));
        const auto info_out=c.arg(4),kind=c.arg(5),ptr=c.arg(6);
        if (!info_out || !kind || !ptr) return invalid;
        m.write<Va>(info_out,0);
        m.write<Word>(kind,0);
        m.write<Va>(ptr,0);
        for (std::size_t i=0;i<model.infos.size();++i) {
            const auto& info=*model.infos[i];
            if ((info.kind==Enum || info.kind==Module) && fold_case(info.name)==key) {
                // DESCKIND_TYPECOMP with the type's ITypeComp.
                auto obj=view(m,lib,i,false);
                m.write<Word>(kind,3);
                m.write<Va>(ptr,obj->self+16);
                return ok;
            }
            if (info.kind!=Enum && info.kind!=Module) continue;
            for (const auto& v : info.vars) if (fold_case(v.name)==key) {
                auto obj=view(m,lib,i,false);
                m.write<Va>(info_out,obj->self);
                m.write<Word>(kind,2); // DESCKIND_VARDESC
                m.write<Va>(ptr,vardesc(m,v));
                return ok;
            }
            for (const auto& f : info.funcs) if (fold_case(f.name)==key) {
                if (flags && !(f.invkind&flags)) return type_mismatch;
                auto obj=view(m,lib,i,false);
                m.write<Va>(info_out,obj->self);
                m.write<Word>(kind,1); // DESCKIND_FUNCDESC
                m.write<Va>(ptr,funcdesc(m,f));
                return ok;
            }
        }
        return ok;
    }
    if (slot==4) { // BindType(name, hash, info*, comp*)
        if (!c.arg(3)) return invalid;
        m.write<Va>(c.arg(3),0);
        if (c.arg(4)) m.write<Va>(c.arg(4),0);
        for (std::size_t i=0;i<model.infos.size();++i)
            if (fold_case(model.infos[i]->name)==key) return give_info(m,lib,i,false,c.arg(3));
        return ok;
    }
    return not_implemented;
}

// ---- ICreateTypeLib2 --------------------------------------------------------

Word Automation::TypeLibs::create_lib_call(Call& c,const std::shared_ptr<LibObj>& lib,unsigned slot) {
    auto& m=c.memory;
    auto& model=*lib->model;
    switch (slot) {
    case 3: { // CreateTypeInfo(name, kind, ICreateTypeInfo**)
        const auto out=c.arg(3);
        if (!out || !c.arg(1)) return invalid;
        m.write<Va>(out,0);
        const auto name=c.wide(c.arg(1));
        const auto kind=Word(c.arg(2));
        if (kind>Union) return invalid;
        for (const auto& info : model.infos) if (fold_case(info->name)==fold_case(name)) return name_conflict;
        auto info=std::make_shared<Info>();
        info->name=name;
        info->kind=kind;
        info->align=kind==Interface || kind==Dispatch || kind==Coclass ? 8 : 4;
        if (kind==Dispatch) info->flags=fdispatchable;
        if (kind==Interface || kind==Dispatch) info->size=8;
        if (kind==Module) info->size=2;
        model.infos.push_back(info);
        auto obj=view(m,lib,model.infos.size()-1,false);
        m.write(out,obj->self+8);
        return ok;
    }
    case 4: if (!c.arg(1)) return invalid; model.name=c.wide(c.arg(1)); model.has_name=true; return ok;
    case 5: model.major=Short(c.arg(1)); model.minor=Short(c.arg(2)); return ok; // WORDs
    case 6: if (!c.arg(1)) return invalid; model.guid=m.read<Guid>(c.arg(1)); return ok;
    case 7: if (!c.arg(1)) return invalid; model.doc=c.wide(c.arg(1)); model.has_doc=true; return ok;
    case 8: if (!c.arg(1)) return invalid; model.helpfile=c.wide(c.arg(1)); model.has_helpfile=true; return ok;
    case 9: model.help=Word(c.arg(1)); return ok;
    case 10: model.lcid=Word(c.arg(1)); return ok;
    case 11: model.flags=Short(c.arg(1)); return ok;
    case 12: { // SaveAllChanges
        if (!files || model.path.empty()) return io_error;
        for (std::size_t i=0;i<model.infos.size();++i) layout(m,lib,i);
        const auto bytes=write_msft(model);
        try {
            const auto file=files->open(model.path,0x40000000u,0,2);
            file->write(bytes.data(),bytes.size());
        } catch (const FileError&) { return io_error; }
        return ok;
    }
    case 13: { // DeleteTypeInfo(name)
        if (!c.arg(1)) return invalid;
        const auto key=fold_case(c.wide(c.arg(1)));
        for (auto it=model.infos.begin();it!=model.infos.end();++it)
            if (fold_case((*it)->name)==key) { model.infos.erase(it); return ok; }
        return element_not_found;
    }
    case 14: // SetCustData(guid, VARIANT*)
        if (!c.arg(1) || !c.arg(2)) return invalid;
        set_custom(model.custom,m.read<Guid>(c.arg(1)),in_variant(m,c.arg(2)));
        return ok;
    case 15: model.help_string_context=Word(c.arg(1)); return ok;
    case 16: if (!c.arg(1)) return invalid; model.helpdll=c.wide(c.arg(1)); return ok;
    default: return not_implemented;
    }
}

// ---- ITypeInfo2 ---------------------------------------------------------------

Word Automation::TypeLibs::info_call(Call& c,const std::shared_ptr<InfoObj>& obj,unsigned slot,Va teb) {
    auto& m=c.memory;
    const auto& lib=obj->lib;
    auto& model=*lib->model;
    auto& info=raw(*obj);
    switch (slot) {
    case 0: {
        if (const auto status=query(m,obj->self,c.arg(1),c.arg(2),false,lib->writable)) return status;
        retain(obj);
        return ok;
    }
    case 1: retain(obj); return obj->refs;
    case 2: return release_info(*obj);
    default: break;
    }
    const auto shown=show(m,*obj);
    switch (slot) {
    case 3: { // GetTypeAttr(TYPEATTR**)
        if (!c.arg(1)) return invalid;
        Arena a;
        const auto t=a.alloc(96);
        a.put(t,info.has_guid ? info.guid : Guid{});
        a.put<Word>(t+16,model.lcid);
        a.put<Long>(t+24,member_nil);
        a.put<Long>(t+28,member_nil);
        a.put<Word>(t+40,info.size);
        a.put<Word>(t+44,shown.kind);
        a.put<Short>(t+48,Short(shown.funcs.size()));
        a.put<Short>(t+50,Short(info.vars.size()));
        a.put<Short>(t+52,Short(shown.impls.size()));
        a.put<Short>(t+54,shown.vft);
        a.put<Short>(t+56,info.align);
        a.put<Short>(t+58,shown.flags);
        a.put<Short>(t+60,info.major);
        a.put<Short>(t+62,info.minor);
        if (info.kind==Alias) typedesc(a,t+64,info.alias);
        m.write<Va>(c.arg(1),a.commit(m,vm));
        return ok;
    }
    case 4: // GetTypeComp
        if (!c.arg(1)) return invalid;
        retain(obj);
        m.write<Va>(c.arg(1),obj->self+16);
        return ok;
    case 5: { // GetFuncDesc(index, FUNCDESC**)
        if (!c.arg(2)) return invalid;
        m.write<Va>(c.arg(2),0);
        if (Word(c.arg(1))>=shown.funcs.size()) return element_not_found;
        m.write<Va>(c.arg(2),funcdesc(m,shown.funcs[Word(c.arg(1))]));
        return ok;
    }
    case 6: { // GetVarDesc(index, VARDESC**)
        if (!c.arg(2)) return invalid;
        m.write<Va>(c.arg(2),0);
        if (Word(c.arg(1))>=info.vars.size()) return element_not_found;
        m.write<Va>(c.arg(2),vardesc(m,info.vars[Word(c.arg(1))]));
        return ok;
    }
    case 7: { // GetNames(memid, names*, max, count*)
        const auto memid=Long(c.arg(1));
        const Va out=c.arg(2),count=c.arg(4);
        const Word limit=Word(c.arg(3));
        if (!out || !count) return invalid;
        std::vector<Text> names;
        bool found=false;
        const auto all=visible(m,*obj);
        for (const auto& f : all) if (f.memid==memid) {
            names.push_back(f.name);
            for (const auto& p : f.params) names.push_back(p.named ? p.name : Text());
            found=true;
            break;
        }
        if (!found) for (const auto& v : info.vars) if (v.memid==memid) { names.push_back(v.name); found=true; break; }
        if (!found) { m.write<Word>(count,0); return element_not_found; }
        // Unnamed trailing parameters are not reported.
        while (names.size()>1 && names.back().empty()) names.pop_back();
        const auto n=std::min<std::size_t>(limit,names.size());
        for (std::size_t i=0;i<n;++i) m.write<Va>(out+8*i,names[i].empty() && i ? 0 : bstr(m,names[i]));
        m.write<Word>(count,Word(n));
        return ok;
    }
    case 8: { // GetRefTypeOfImplType(index, href*)
        if (!c.arg(2)) return invalid;
        const auto index=Long(c.arg(1));
        if (index==-1) {
            if (dual(info) && !obj->iface) { m.write<Word>(c.arg(2),0xfffffffe); return ok; }
            return element_not_found;
        }
        if (index<0 || std::size_t(index)>=shown.impls.size()) return element_not_found;
        m.write<Word>(c.arg(2),shown.impls[std::size_t(index)].href);
        return ok;
    }
    case 9: { // GetImplTypeFlags(index, flags*)
        if (!c.arg(2)) return invalid;
        const auto index=Word(c.arg(1));
        if (index>=shown.impls.size()) { m.write<Long>(c.arg(2),0); return element_not_found; }
        m.write<Long>(c.arg(2),shown.impls[index].flags);
        return ok;
    }
    case 10: { // GetIDsOfNames(names, count, memids*)
        const Va names=c.arg(1),out=c.arg(3);
        const Word count=Word(c.arg(2));
        if (!names || !out || !count) return invalid;
        const auto key=fold_case(c.wide(m.read<Va>(names)));
        std::vector<Long> ids(count,member_nil);
        const auto all=visible(m,*obj);
        const Func* hit=nullptr;
        for (const auto& f : all) if (fold_case(f.name)==key) { hit=&f; break; }
        if (hit) {
            ids[0]=hit->memid;
            for (Word i=1;i<count;++i) {
                const auto pname=fold_case(c.wide(m.read<Va>(names+8*i)));
                for (std::size_t j=0;j<hit->params.size();++j)
                    if (fold_case(hit->params[j].name)==pname) { ids[i]=Long(j); break; }
            }
        } else {
            for (const auto& v : info.vars) if (fold_case(v.name)==key) { ids[0]=v.memid; break; }
            if (ids[0]==member_nil) {
                // Members of base interfaces in other libraries.
                m.write(out,ids.data(),4*ids.size());
                return unknown_name;
            }
        }
        m.write(out,ids.data(),4*ids.size());
        return std::ranges::find(ids,member_nil)==ids.end() ? ok : unknown_name;
    }
    case 11: return invoke(c,obj,teb);
    case 12: { // GetDocumentation(memid, name*, doc*, context*, helpfile*)
        const auto memid=Long(c.arg(1));
        if (memid==member_nil) {
            out_bstr(m,c.arg(2),info.name);
            out_bstr(m,c.arg(3),info.doc,!info.doc.empty());
            if (c.arg(4)) m.write<Word>(c.arg(4),info.help);
        } else {
            bool found=false;
            for (const auto& f : visible(m,*obj)) if (f.memid==memid) {
                out_bstr(m,c.arg(2),f.name);
                out_bstr(m,c.arg(3),f.doc,!f.doc.empty());
                if (c.arg(4)) m.write<Word>(c.arg(4),f.help);
                found=true;
                break;
            }
            if (!found) for (const auto& v : info.vars) if (v.memid==memid) {
                out_bstr(m,c.arg(2),v.name);
                out_bstr(m,c.arg(3),v.doc,!v.doc.empty());
                if (c.arg(4)) m.write<Word>(c.arg(4),v.help);
                found=true;
                break;
            }
            if (!found) return element_not_found;
        }
        out_bstr(m,c.arg(5),model.helpfile,model.has_helpfile || !model.helpfile.empty());
        return ok;
    }
    case 13: { // GetDllEntry(memid, invkind, dll*, name*, ordinal*)
        if (info.kind!=Module) return bad_module_kind;
        const auto memid=Long(c.arg(1));
        const auto invkind=Word(c.arg(2));
        for (const auto& f : info.funcs) {
            if (f.memid!=memid || (invkind && !(f.invkind&invkind))) continue;
            if (!f.has_entry) return element_not_found;
            out_bstr(m,c.arg(3),info.dll,!info.dll.empty());
            out_bstr(m,c.arg(4),f.entry,!f.entry_ordinal);
            if (c.arg(5)) m.write<Short>(c.arg(5),f.entry_ordinal ? f.ordinal : 0);
            return ok;
        }
        return element_not_found;
    }
    case 14: { // GetRefTypeInfo(href, info*)
        if (!c.arg(2)) return invalid;
        m.write<Va>(c.arg(2),0);
        const auto target=resolve(m,lib,Word(c.arg(1)),obj.get());
        if (!target) return Word(c.arg(1))==0xfffffffe ? element_not_found : invalid;
        return give_target(m,*target,c.arg(2));
    }
    case 15: // AddressOfMember
        if (c.arg(3)) m.write<Va>(c.arg(3),0);
        return info.kind==Module ? not_implemented : bad_module_kind;
    case 16: // CreateInstance
        if (c.arg(3)) m.write<Va>(c.arg(3),0);
        return info.kind==Coclass ? not_implemented : wrong_type_kind;
    case 17: if (c.arg(2)) m.write<Va>(c.arg(2),0); return ok; // GetMops
    case 18: { // GetContainingTypeLib(lib*, index*)
        if (c.arg(2)) m.write<Word>(c.arg(2),Word(obj->index));
        if (c.arg(1)) return give_lib(m,lib,c.arg(1));
        return ok;
    }
    case 19: vm.release(c.arg(1)); return ok; // ReleaseTypeAttr
    case 20: case 21: release_desc(m,c.arg(1)); return ok; // ReleaseFuncDesc, ReleaseVarDesc
    case 22: if (!c.arg(1)) return invalid; m.write<Word>(c.arg(1),shown.kind); return ok; // GetTypeKind
    case 23: if (!c.arg(1)) return invalid; m.write<Word>(c.arg(1),shown.flags); return ok; // GetTypeFlags
    case 24: { // GetFuncIndexOfMemId(memid, invkind, index*)
        if (!c.arg(3)) return invalid;
        const auto memid=Long(c.arg(1));
        const auto invkind=Word(c.arg(2));
        for (std::size_t i=0;i<shown.funcs.size();++i)
            if (shown.funcs[i].memid==memid && (!invkind || (shown.funcs[i].invkind&invkind))) {
                m.write<Word>(c.arg(3),Word(i));
                return ok;
            }
        return element_not_found;
    }
    case 25: { // GetVarIndexOfMemId(memid, index*)
        if (!c.arg(2)) return invalid;
        for (std::size_t i=0;i<info.vars.size();++i)
            if (info.vars[i].memid==Long(c.arg(1))) { m.write<Word>(c.arg(2),Word(i)); return ok; }
        return element_not_found;
    }
    case 26: return custom_out(m,info.custom,c.arg(1),c.arg(2)); // GetCustData
    case 27: { // GetFuncCustData(index, guid, VARIANT*)
        if (Word(c.arg(1))>=shown.funcs.size()) return element_not_found;
        return custom_out(m,shown.funcs[Word(c.arg(1))].custom,c.arg(2),c.arg(3));
    }
    case 28: { // GetParamCustData(func, param, guid, VARIANT*)
        if (Word(c.arg(1))>=shown.funcs.size()) return element_not_found;
        const auto& f=shown.funcs[Word(c.arg(1))];
        if (Word(c.arg(2))>=f.params.size()) return element_not_found;
        return custom_out(m,f.params[Word(c.arg(2))].custom,c.arg(3),c.arg(4));
    }
    case 29: { // GetVarCustData
        if (Word(c.arg(1))>=info.vars.size()) return element_not_found;
        return custom_out(m,info.vars[Word(c.arg(1))].custom,c.arg(2),c.arg(3));
    }
    case 30: { // GetImplTypeCustData
        if (Word(c.arg(1))>=shown.impls.size()) return element_not_found;
        return custom_out(m,shown.impls[Word(c.arg(1))].custom,c.arg(2),c.arg(3));
    }
    case 31: { // GetDocumentation2(memid, lcid, help string*, context*, dll*)
        const auto memid=Long(c.arg(1));
        if (memid==member_nil) {
            out_bstr(m,c.arg(3),info.doc,!info.doc.empty());
            if (c.arg(4)) m.write<Word>(c.arg(4),info.help_string_context);
        } else {
            bool found=false;
            for (const auto& f : shown.funcs) if (f.memid==memid) {
                out_bstr(m,c.arg(3),f.doc,!f.doc.empty());
                if (c.arg(4)) m.write<Word>(c.arg(4),f.help_string_context);
                found=true;
                break;
            }
            if (!found) for (const auto& v : info.vars) if (v.memid==memid) {
                out_bstr(m,c.arg(3),v.doc,!v.doc.empty());
                if (c.arg(4)) m.write<Word>(c.arg(4),v.help_string_context);
                found=true;
                break;
            }
            if (!found) return element_not_found;
        }
        out_bstr(m,c.arg(5),model.helpdll,!model.helpdll.empty());
        return ok;
    }
    case 32: return all_custom(m,info.custom,c.arg(1));
    case 33:
        if (Word(c.arg(1))>=shown.funcs.size()) return element_not_found;
        return all_custom(m,shown.funcs[Word(c.arg(1))].custom,c.arg(2));
    case 34: {
        if (Word(c.arg(1))>=shown.funcs.size()) return element_not_found;
        const auto& f=shown.funcs[Word(c.arg(1))];
        if (Word(c.arg(2))>=f.params.size()) return element_not_found;
        return all_custom(m,f.params[Word(c.arg(2))].custom,c.arg(3));
    }
    case 35:
        if (Word(c.arg(1))>=info.vars.size()) return element_not_found;
        return all_custom(m,info.vars[Word(c.arg(1))].custom,c.arg(2));
    case 36:
        if (Word(c.arg(1))>=shown.impls.size()) return element_not_found;
        return all_custom(m,shown.impls[Word(c.arg(1))].custom,c.arg(2));
    default: return not_implemented;
    }
}

// ITypeComp on a typeinfo binds its members and those of base interfaces.
Word Automation::TypeLibs::info_comp(Call& c,const std::shared_ptr<InfoObj>& obj,unsigned slot) {
    auto& m=c.memory;
    if (slot==0) {
        if (const auto status=query(m,obj->self,c.arg(1),c.arg(2),false,obj->lib->writable)) return status;
        retain(obj);
        return ok;
    }
    if (slot==1) { retain(obj); return obj->refs; }
    if (slot==2) return release_info(*obj);
    if (!c.arg(1)) return invalid;
    const auto key=fold_case(c.wide(c.arg(1)));
    if (slot==3) { // Bind(name, hash, flags, info*, desckind*, bindptr*)
        const auto flags=Word(c.arg(3));
        const auto info_out=c.arg(4),kind=c.arg(5),ptr=c.arg(6);
        if (!info_out || !kind || !ptr) return invalid;
        m.write<Va>(info_out,0);
        m.write<Word>(kind,0);
        m.write<Va>(ptr,0);
        const auto all=visible(m,*obj);
        bool named=false;
        for (const auto& f : all) {
            if (fold_case(f.name)!=key) continue;
            named=true;
            if (flags && !(f.invkind&flags)) continue;
            retain(obj);
            m.write<Va>(info_out,obj->self);
            m.write<Word>(kind,1);
            m.write<Va>(ptr,funcdesc(m,f));
            return ok;
        }
        for (const auto& v : raw(*obj).vars) if (fold_case(v.name)==key) {
            retain(obj);
            m.write<Va>(info_out,obj->self);
            m.write<Word>(kind,2);
            m.write<Va>(ptr,vardesc(m,v));
            return ok;
        }
        return named ? type_mismatch : ok;
    }
    if (slot==4) { // BindType: types are not nested in a typeinfo
        if (c.arg(3)) m.write<Va>(c.arg(3),0);
        if (c.arg(4)) m.write<Va>(c.arg(4),0);
        return ok;
    }
    return not_implemented;
}

// Size and alignment of a member type for LayOut.
std::pair<Word,Word> Automation::TypeLibs::type_size(Memory& m,const std::shared_ptr<LibObj>& lib,const Type& t,unsigned depth) {
    switch (t.vt) {
    case 16: case 17: return {1,1};
    case 2: case 18: case 11: return {2,2};
    case 3: case 4: case 10: case 19: case 22: case 23: case 25: return {4,4};
    case 12: return {24,8};
    case 14: return {16,8};
    case 28: {
        auto [size,align]=t.inner ? type_size(m,lib,*t.inner,depth+1) : std::pair<Word,Word>{0,1};
        Word count=1;
        for (const auto& b : t.bounds) count*=b.first;
        return {size*count,align};
    }
    case 29: {
        if (depth>16) return {4,4};
        auto target=resolve(m,lib,t.href);
        if (!target) return {4,4};
        if (target->lib==lib) layout(m,lib,target->index,depth+1);
        const auto& info=*target->lib->model->infos.at(target->index);
        if (info.kind==Alias) return type_size(m,target->lib,info.alias,depth+1);
        if (info.kind==Interface || info.kind==Dispatch || info.kind==Coclass) return {8,8};
        if (info.kind==Enum) return {4,4};
        return {info.size,std::max<Word>(1,info.align)};
    }
    default: return {8,8};
    }
}

// https://learn.microsoft.com/windows/win32/api/oaidl/nf-oaidl-icreatetypeinfo-layout
void Automation::TypeLibs::layout(Memory& m,const std::shared_ptr<LibObj>& lib,std::size_t index,unsigned depth) {
    auto& info=*lib->model->infos.at(index);
    if (depth>16) return;
    if (info.kind==Interface || dual(info)) {
        Word base_vft=0;
        if (!info.impls.empty()) {
            if (auto parent=resolve(m,lib,info.impls[0].href)) {
                if (parent->lib==lib && parent->index!=index) layout(m,lib,parent->index,depth+1);
                const auto& p=*parent->lib->model->infos.at(parent->index);
                base_vft=p.vft;
                if (p.flags&fdispatchable) info.flags|=fdispatchable;
                if (p.has_guid && p.guid==iid_dispatch) info.flags|=fdispatchable;
            }
        }
        Word vft=base_vft;
        for (auto& f : info.funcs) {
            if (f.funckind==0 || f.funckind==1) { f.vft=std::int16_t(vft); vft+=8; }
        }
        info.vft=Short(vft);
        info.size=8;
        info.align=8;
    } else if (info.kind==Dispatch) {
        info.vft=7*8;
        info.size=8;
        info.align=8;
        info.flags|=fdispatchable;
    } else if (info.kind==Record || info.kind==Union) {
        Word offset=0,size=0,align=1;
        for (auto& v : info.vars) {
            if (v.kind!=0) continue;
            auto [s,a]=type_size(m,lib,v.type,depth+1);
            a=std::min<Word>(a,8);
            align=std::max(align,a);
            if (info.kind==Union) { v.offset=0; size=std::max(size,s); }
            else {
                offset=(offset+a-1)/a*a;
                v.offset=offset;
                offset+=s;
                size=offset;
            }
        }
        info.size=(size+align-1)/align*align;
        info.align=Short(align);
    } else if (info.kind==Enum) {
        info.size=4;
        info.align=4;
    } else if (info.kind==Alias) {
        auto [s,a]=type_size(m,lib,info.alias,depth+1);
        info.size=s;
        info.align=Short(a);
    }
}

// ---- ICreateTypeInfo2 -------------------------------------------------------

Word Automation::TypeLibs::create_info_call(Call& c,const std::shared_ptr<InfoObj>& obj,unsigned slot) {
    auto& m=c.memory;
    auto& info=raw(*obj);
    auto func=[&](Word index) -> Func* { return index<info.funcs.size() ? &info.funcs[index] : nullptr; };
    auto var=[&](Word index) -> Var* { return index<info.vars.size() ? &info.vars[index] : nullptr; };
    switch (slot) {
    case 3: if (!c.arg(1)) return invalid; info.guid=m.read<Guid>(c.arg(1)); info.has_guid=true; return ok;
    case 4: { // SetTypeFlags
        const auto flags=Short(c.arg(1));
        if ((flags&fdual) && info.kind!=Dispatch && info.kind!=Interface) return invalid;
        info.flags=flags;
        if (flags&fdual) {
            info.flags|=foleautomation|fdispatchable;
            if (info.kind==Interface && info.impls.empty()) info.impls.push_back({dispatch_href(*obj->lib),0,{}});
        }
        return ok;
    }
    case 5: if (!c.arg(1)) return invalid; info.doc=c.wide(c.arg(1)); return ok;
    case 6: info.help=Word(c.arg(1)); return ok;
    case 7: info.major=Short(c.arg(1)); info.minor=Short(c.arg(2)); return ok;
    case 8: { // AddRefTypeInfo(ITypeInfo*, href*)
        if (!c.arg(1) || !c.arg(2)) return invalid;
        int iface{};
        auto other=find(infos,c.arg(1),iface);
        if (!other || iface!=0) return invalid;
        if (other->lib==obj->lib) {
            m.write<Word>(c.arg(2),local_href(other->index));
            return ok;
        }
        const auto& olib=*other->lib->model;
        const auto& target=*olib.infos.at(other->index);
        auto& imports=obj->lib->model->imports;
        for (std::size_t i=0;i<imports.size();++i)
            if (imports[i].lib==olib.guid && imports[i].type==target.guid) {
                m.write<Word>(c.arg(2),import_href(i));
                return ok;
            }
        Import imp;
        imp.lib=olib.guid;
        imp.major=olib.major;
        imp.minor=olib.minor;
        imp.lcid=olib.lcid;
        imp.file=olib.path.substr(olib.path.find_last_of(u'\\')+1);
        imp.by_guid=target.has_guid;
        imp.type=target.guid;
        imp.index=Word(other->index);
        imp.kind=target.kind;
        imports.push_back(imp);
        obj->lib->imports.resize(imports.size());
        obj->lib->imports.back()=other->lib;
        if (target.has_guid && target.guid==iid_dispatch) obj->lib->model->dispatch=import_href(imports.size()-1);
        m.write<Word>(c.arg(2),import_href(imports.size()-1));
        return ok;
    }
    case 9: { // AddFuncDesc(index, FUNCDESC*)
        const auto index=Word(c.arg(1));
        const auto fd=c.arg(2);
        if (!fd) return invalid;
        if (index>info.funcs.size()) return element_not_found;
        if (info.kind!=Interface && info.kind!=Dispatch && info.kind!=Module) return wrong_type_kind;
        Func f;
        f.memid=m.read<Long>(fd);
        f.funckind=m.read<Word>(fd+24);
        f.invkind=m.read<Word>(fd+28);
        f.callconv=m.read<Word>(fd+32);
        const auto nparams=m.read<std::int16_t>(fd+36);
        f.optional=m.read<std::int16_t>(fd+38);
        f.vft=m.read<std::int16_t>(fd+40);
        f.result=read_type(m,fd+48);
        f.flags=m.read<Short>(fd+80);
        if (!f.invkind || (f.invkind&~15u) || nparams<0) return invalid;
        if (f.funckind==4 && info.kind!=Dispatch) return invalid; // FUNC_DISPATCH
        if (info.kind==Module && f.funckind!=3) return invalid;   // FUNC_STATIC
        if (f.invkind&(4|8)) {
            if (!nparams) return invalid;
        }
        const auto params=m.read<Va>(fd+16);
        for (std::int16_t i=0;i<nparams;++i) {
            const auto e=params+32*Va(i);
            Param p;
            p.type=read_type(m,e);
            p.flags=m.read<Short>(e+24);
            if (p.flags&fhasdefault) {
                const auto ex=m.read<Va>(e+16);
                if (!ex) return invalid;
                p.fallback=in_variant(m,ex+8);
            }
            f.params.push_back(std::move(p));
        }
        if (f.memid==member_nil) f.memid=Long(0x60000000+index);
        for (const auto& other : info.funcs)
            if (other.memid==f.memid && (other.invkind&f.invkind)) return name_conflict;
        info.funcs.insert(info.funcs.begin()+Long(index),std::move(f));
        return ok;
    }
    case 10: { // AddImplType(index, href)
        const auto index=Word(c.arg(1));
        if (info.kind==Coclass) {
            if (index>info.impls.size()) return element_not_found;
            info.impls.insert(info.impls.begin()+Long(index),Impl{Word(c.arg(2)),0,{}});
            return ok;
        }
        if (info.kind!=Interface && info.kind!=Dispatch) return wrong_type_kind;
        if (index!=0 && !(info.kind==Dispatch && index==1)) return element_not_found;
        if (!info.impls.empty() && index==0) info.impls[0].href=Word(c.arg(2));
        else info.impls.push_back(Impl{Word(c.arg(2)),0,{}});
        return ok;
    }
    case 11: { // SetImplTypeFlags(index, flags)
        const auto index=Word(c.arg(1));
        if (info.kind!=Coclass) return wrong_type_kind;
        if (index>=info.impls.size()) return element_not_found;
        info.impls[index].flags=Long(c.arg(2));
        return ok;
    }
    case 12: { // SetAlignment
        const auto align=Word(c.arg(1));
        if (align>16 || (align && (align&(align-1)))) return invalid;
        info.align=Short(align ? align : 1);
        return ok;
    }
    case 13: if (c.arg(1)) info.schema=c.wide(c.arg(1)); return ok; // SetSchema
    case 14: { // AddVarDesc(index, VARDESC*)
        const auto index=Word(c.arg(1));
        const auto vd=c.arg(2);
        if (!vd) return invalid;
        if (index>info.vars.size()) return element_not_found;
        if (info.kind==Interface || info.kind==Coclass || info.kind==Alias) return wrong_type_kind;
        Var v;
        v.memid=m.read<Long>(vd);
        v.kind=m.read<Word>(vd+60);
        v.flags=m.read<Short>(vd+56);
        v.type=read_type(m,vd+24);
        if (v.kind==2) {
            const auto value=m.read<Va>(vd+16);
            if (!value) return invalid;
            v.value=in_variant(m,value);
        } else v.offset=m.read<Word>(vd+16);
        if (v.memid==member_nil) v.memid=Long(0x40000000+index);
        info.vars.insert(info.vars.begin()+Long(index),std::move(v));
        return ok;
    }
    case 15: { // SetFuncAndParamNames(index, names, count)
        auto* f=func(Word(c.arg(1)));
        const Va names=c.arg(2);
        const Word count=Word(c.arg(3));
        if (!names || !count) return invalid;
        if (!f) return element_not_found;
        const bool put=f->invkind&(4|8);
        if (count>f->params.size()+1 || (put && count>f->params.size())) return element_not_found;
        const auto first=c.wide(m.read<Va>(names));
        for (const auto& other : info.funcs)
            if (&other!=f && fold_case(other.name)==fold_case(first) &&
                !(other.invkind&(2|4|8) && f->invkind&(2|4|8))) return name_conflict;
        f->name=first;
        for (Word i=1;i<count;++i) {
            const auto p=m.read<Va>(names+8*i);
            if (!p) return invalid;
            f->params[i-1].name=c.wide(p);
            f->params[i-1].named=true;
        }
        return ok;
    }
    case 16: { // SetVarName(index, name)
        auto* v=var(Word(c.arg(1)));
        if (!c.arg(2)) return invalid;
        if (!v) return element_not_found;
        v->name=c.wide(c.arg(2));
        return ok;
    }
    case 17: { // SetTypeDescAlias(TYPEDESC*)
        if (!c.arg(1)) return invalid;
        if (info.kind!=Alias) return wrong_type_kind;
        info.alias=read_type(m,c.arg(1));
        return ok;
    }
    case 18: { // DefineFuncAsDllEntry(index, dll, proc)
        auto* f=func(Word(c.arg(1)));
        if (info.kind!=Module) return bad_module_kind;
        if (!f) return element_not_found;
        if (!c.arg(2)) return invalid;
        info.dll=c.wide(c.arg(2));
        f->has_entry=true;
        if (c.arg(3)>>16) { f->entry=c.wide(c.arg(3)); f->entry_ordinal=false; }
        else { f->ordinal=Short(c.arg(3)); f->entry_ordinal=true; }
        return ok;
    }
    case 19: { auto* f=func(Word(c.arg(1))); if (!f) return element_not_found; if (!c.arg(2)) return invalid; f->doc=c.wide(c.arg(2)); return ok; }
    case 20: { auto* v=var(Word(c.arg(1))); if (!v) return element_not_found; if (!c.arg(2)) return invalid; v->doc=c.wide(c.arg(2)); return ok; }
    case 21: { auto* f=func(Word(c.arg(1))); if (!f) return element_not_found; f->help=Word(c.arg(2)); return ok; }
    case 22: { auto* v=var(Word(c.arg(1))); if (!v) return element_not_found; v->help=Word(c.arg(2)); return ok; }
    case 23: return ok; // SetMops
    case 24: return ok; // SetTypeIdldesc
    case 25: layout(m,obj->lib,obj->index); return ok; // LayOut
    case 26: { // DeleteFuncDesc(index)
        if (Word(c.arg(1))>=info.funcs.size()) return element_not_found;
        info.funcs.erase(info.funcs.begin()+Long(c.arg(1)));
        return ok;
    }
    case 27: { // DeleteFuncDescByMemId(memid, invkind)
        for (auto it=info.funcs.begin();it!=info.funcs.end();++it)
            if (it->memid==Long(c.arg(1)) && (it->invkind&Word(c.arg(2)))) { info.funcs.erase(it); return ok; }
        return element_not_found;
    }
    case 28: {
        if (Word(c.arg(1))>=info.vars.size()) return element_not_found;
        info.vars.erase(info.vars.begin()+Long(c.arg(1)));
        return ok;
    }
    case 29: {
        for (auto it=info.vars.begin();it!=info.vars.end();++it)
            if (it->memid==Long(c.arg(1))) { info.vars.erase(it); return ok; }
        return element_not_found;
    }
    case 30: {
        if (Word(c.arg(1))>=info.impls.size()) return element_not_found;
        info.impls.erase(info.impls.begin()+Long(c.arg(1)));
        return ok;
    }
    case 31: if (!c.arg(1) || !c.arg(2)) return invalid; set_custom(info.custom,m.read<Guid>(c.arg(1)),in_variant(m,c.arg(2))); return ok;
    case 32: {
        auto* f=func(Word(c.arg(1)));
        if (!c.arg(2) || !c.arg(3)) return invalid;
        if (!f) return element_not_found;
        set_custom(f->custom,m.read<Guid>(c.arg(2)),in_variant(m,c.arg(3)));
        return ok;
    }
    case 33: {
        auto* f=func(Word(c.arg(1)));
        if (!c.arg(3) || !c.arg(4)) return invalid;
        if (!f || Word(c.arg(2))>=f->params.size()) return element_not_found;
        set_custom(f->params[Word(c.arg(2))].custom,m.read<Guid>(c.arg(3)),in_variant(m,c.arg(4)));
        return ok;
    }
    case 34: {
        auto* v=var(Word(c.arg(1)));
        if (!c.arg(2) || !c.arg(3)) return invalid;
        if (!v) return element_not_found;
        set_custom(v->custom,m.read<Guid>(c.arg(2)),in_variant(m,c.arg(3)));
        return ok;
    }
    case 35: {
        if (!c.arg(2) || !c.arg(3)) return invalid;
        if (Word(c.arg(1))>=info.impls.size()) return element_not_found;
        set_custom(info.impls[Word(c.arg(1))].custom,m.read<Guid>(c.arg(2)),in_variant(m,c.arg(3)));
        return ok;
    }
    case 36: info.help_string_context=Word(c.arg(1)); return ok;
    case 37: { auto* f=func(Word(c.arg(1))); if (!f) return element_not_found; f->help_string_context=Word(c.arg(2)); return ok; }
    case 38: { auto* v=var(Word(c.arg(1))); if (!v) return element_not_found; v->help_string_context=Word(c.arg(2)); return ok; }
    case 39: return not_implemented; // Invalidate
    case 40: if (!c.arg(1)) return invalid; info.name=c.wide(c.arg(1)); return ok; // SetName
    default: return not_implemented;
    }
}

// https://learn.microsoft.com/windows/win32/api/oaidl/nf-oaidl-itypeinfo-invoke
// Vtable members of interfaces (including the dual interface behind a
// dispatch view) are called directly. Arguments arrive in reverse order.
Word Automation::TypeLibs::invoke(Call& c,const std::shared_ptr<InfoObj>& obj,Va teb) {
    auto& m=c.memory;
    const auto instance=c.arg(1),params=c.arg(4),out=c.arg(5),excep=c.arg(6),error=c.arg(7);
    const auto memid=Long(c.arg(2));
    const auto flags=Short(c.arg(3));
    if (!instance || !params) return invalid;
    const auto& info=raw(*obj);
    if (info.kind!=Interface && !dual(info)) return info.kind==Dispatch ? no_member : bad_module_kind;
    std::vector<Func> all;
    chain(m,Target{obj->lib,obj->index,true},all);
    const Func* hit=nullptr;
    bool named=false;
    for (const auto& f : all) {
        if (f.memid!=memid) continue;
        named=true;
        if (f.invkind&flags) { hit=&f; break; }
    }
    if (!hit) return named ? no_member : no_member;
    const auto f=*hit;
    struct Args { Va values,names; Word count,named; } args;
    m.read(params,&args,sizeof(args));
    if (args.named>args.count || (args.count && !args.values) || (args.named && !args.names)) return invalid;
    const bool put=f.invkind&(4|8);
    std::size_t formal=f.params.size();
    const bool retval=formal && (f.params.back().flags&fretval);
    if (retval) --formal;
    // Map formal positions to DISPPARAMS slots.
    std::vector<Long> slots(formal,-1);
    for (Word i=0;i<args.named;++i) {
        const auto id=m.read<Long>(args.names+4*i);
        const auto position=put && id==-3 ? Long(formal)-1 : id;
        if (position<0 || std::size_t(position)>=formal) { if (error) m.write<Word>(error,i); return no_parameter; }
        slots[std::size_t(position)]=Long(i);
    }
    Word positional=args.count-args.named;
    for (std::size_t i=0,used=0;i<formal && used<positional;++i)
        if (slots[i]<0) { slots[i]=Long(args.count-1-used); ++used; }
    std::size_t required=0;
    for (std::size_t i=0;i<formal;++i)
        if (!(f.params[i].flags&(fopt|fhasdefault))) required=i+1;
    if (args.count>formal || std::count_if(slots.begin(),slots.end(),[](Long s) { return s>=0; })<Long(required)) {
        return bad_count;
    }
    std::vector<Va> words{instance};
    CallbackFp layout;
    std::vector<Value> temporaries;
    Pending scratch{vm,vm.allocate(32*(formal+2),true)};
    if (!scratch.address) return no_memory;
    struct Cleanup {
        Automation& owner;
        Call& c;
        std::vector<Value>& values;
        ~Cleanup() { for (const auto& v : values) try { owner.release(c,v); } catch (...) { /* best effort */ } }
    } cleanup{owner,c,temporaries};
    for (std::size_t i=0;i<formal;++i) {
        const auto& p=f.params[i];
        const auto& type=p.type;
        Va word{};
        const auto temp=scratch.address+32*i;
        if (slots[i]<0) {
            // Missing optional: a default value or DISP_E_PARAMNOTFOUND.
            Value missing{};
            if (p.fallback) {
                missing.type=p.fallback->vt;
                missing.payload=p.fallback->bits;
            } else {
                missing.type=10;
                missing.payload=0x80020004;
            }
            if (type.vt==12) { m.write(temp,missing); word=temp; }
            else if (type.vt==26 && type.inner && type.inner->vt==12) { m.write(temp,missing); word=temp; }
            else word=missing.payload;
            words.push_back(word);
            continue;
        }
        const auto at=args.values+24*Va(slots[i]);
        const auto actual=m.read<Value>(at);
        if (type.vt==26 && type.inner) {
            const auto inner=type.inner->vt;
            if (actual.type==(0x4000|inner)) word=actual.payload;
            else if (inner==12) word=(actual.type&0x4000) && actual.type==(0x4000|12) ? actual.payload : at;
            else if (inner==9 || inner==13 || inner==29) {
                if (actual.type==9 || actual.type==13) {
                    m.write<Va>(temp,actual.payload);
                    word=temp;
                } else if (actual.type==(0x4000|9) || actual.type==(0x4000|13)) word=actual.payload;
            } else {
                Value converted{};
                if (const auto hr=owner.convert(c,actual,inner,0,0x409,converted)) {
                    if (error) m.write<Word>(error,Word(slots[i]));
                    return hr;
                }
                temporaries.push_back(converted);
                m.write(temp,&converted.payload,8);
                word=temp;
            }
            if (!word) { if (error) m.write<Word>(error,Word(slots[i])); return mismatch; }
        } else if (type.vt==12) {
            Value copy=actual;
            if (const auto hr=owner.duplicate(c,copy)) return hr;
            temporaries.push_back(copy);
            m.write(temp,copy);
            word=temp;
        } else if (type.vt==29) {
            // Interfaces, enums and aliases are passed as their payload.
            word=actual.type&0x4000 ? m.read<Va>(actual.payload) : actual.payload;
        } else {
            Value converted{};
            if (const auto hr=owner.convert(c,actual,type.vt,0,0x409,converted)) {
                if (error) m.write<Word>(error,Word(slots[i]));
                return hr;
            }
            temporaries.push_back(converted);
            if (type.vt==14) {
                m.write(temp,converted);
                word=temp;
            } else word=converted.payload;
            if (words.size()<4 && (type.vt==4 || type.vt==5 || type.vt==7))
                layout.slot_bytes[words.size()]=std::uint8_t(type.vt==4 ? 4 : 8);
        }
        words.push_back(word);
    }
    Va result_slot{};
    Type result_type=f.result;
    if (retval) {
        result_slot=scratch.address+32*(formal+1);
        words.push_back(result_slot);
        result_type=f.params.back().type.inner ? *f.params.back().type.inner : base(12);
    }
    if (f.result.vt==4 || f.result.vt==5 || f.result.vt==7) layout.result_bytes=std::uint8_t(f.result.vt==4 ? 4 : 8);
    const auto table_address=m.read<Va>(instance);
    if (!table_address) return invalid;
    const auto target=m.read<Va>(table_address+Va(std::uint16_t(f.vft)));
    if (!target) return invalid;
    const auto before=f.result.vt==25 ? owner.error_generation(teb) : 0;
    const auto value=c.callback_fp(target,words,layout);
    if (f.result.vt==25) {
        const auto hr=Word(value);
        if (hr>>31) return owner.dispatch_error(c,teb,before,hr,excep);
    }
    if (!out) return ok;
    Value answer{};
    if (retval) {
        answer.type=result_type.vt==29 ? 9 : result_type.vt;
        if (result_type.vt==12) answer=m.read<Value>(result_slot);
        else if (result_type.vt==14) m.read(result_slot,&answer,16), answer.type=14;
        else m.read(result_slot,&answer.payload,size_of(result_type.vt));
    } else if (f.result.vt!=24 && f.result.vt!=25) {
        answer.type=f.result.vt;
        const auto size=size_of(f.result.vt);
        answer.payload=size>=8 ? value : value&((Va{1}<<(8*size))-1);
    } else return ok;
    m.write(out,answer);
    return ok;
}

// ---- exports -----------------------------------------------------------------

Word Automation::TypeLibs::api(std::string_view name,Call& c) {
    auto& m=c.memory;
    if (name=="LoadTypeLib" || name=="LoadTypeLibEx") {
        const bool ex=name=="LoadTypeLibEx";
        const auto out=c.arg(ex ? 2 : 1);
        if (!out) return invalid;
        m.write<Va>(out,0);
        if (!c.arg(0)) return invalid;
        const auto path=c.wide(c.arg(0));
        Text resolved;
        std::shared_ptr<Library> model;
        try { model=load_file(m,path,&resolved); }
        catch (const FormatError&) { return cant_load; }
        catch (const FileError&) { return cant_load; }
        if (!model) return cant_load;
        const auto key=fold_case(resolved);
        std::shared_ptr<LibObj> lib;
        if (auto it=cache.find(key);it!=cache.end()) lib=it->second.lock();
        if (lib && lib->model!=model && model!=stdole) lib=nullptr;
        if (!lib) {
            lib=make_lib(m,model,false);
            lib->key=key;
            cache[key]=lib;
            m.write(out,lib->self);
        } else give_lib(m,lib,out);
        if (ex && Word(c.arg(1))==1) register_lib(m,*model,resolved,u"");
        return ok;
    }
    if (name=="LoadRegTypeLib") {
        const auto out=c.arg(4);
        if (!out || !c.arg(0)) return invalid;
        m.write<Va>(out,0);
        const auto lib=m.read<Guid>(c.arg(0));
        std::optional<Text> path;
        if (lib==libid_stdole) path=u"stdole2.tlb";
        else path=registered_path(m,lib,Word(c.arg(1))&0xffff,Word(c.arg(2))&0xffff,Word(c.arg(3)));
        if (!path) return not_registered;
        Pending text{vm,vm.allocate((path->size()+1)*2,true)};
        if (!text.address) return no_memory;
        m.write(text.address,path->data(),path->size()*2);
        const std::array<Va,2> args{text.address,out};
        Call nested(m,args);
        return api("LoadTypeLib",nested);
    }
    if (name=="QueryPathOfRegTypeLib") {
        const auto out=c.arg(4);
        if (!out || !c.arg(0)) return invalid;
        auto path=registered_path(m,m.read<Guid>(c.arg(0)),Word(c.arg(1))&0xffff,Word(c.arg(2))&0xffff,Word(c.arg(3)));
        if (!path) return not_registered;
        m.write<Va>(out,bstr(m,*path));
        return ok;
    }
    if (name=="RegisterTypeLib" || name=="RegisterTypeLibForUser") {
        int iface{};
        auto lib=find(libs,c.arg(0),iface);
        if (!lib || !c.arg(1)) return invalid;
        return register_lib(m,*lib->model,c.wide(c.arg(1)),c.arg(2) ? c.wide(c.arg(2)) : Text());
    }
    if (name=="UnRegisterTypeLib" || name=="UnRegisterTypeLibForUser") {
        if (!c.arg(0)) return invalid;
        const auto lib=m.read<Guid>(c.arg(0));
        const auto major=Word(c.arg(1))&0xffff,minor=Word(c.arg(2))&0xffff,lcid=Word(c.arg(3)),syskind=Word(c.arg(4));
        const auto key=u"TypeLib\\"+guid_text(lib)+u"\\"+dec(major)+u"."+hex(minor);
        const auto path=reg_get(m,key+u"\\"+hex(lcid)+u"\\"+(syskind==3 ? u"win64" : u"win32"));
        if (!path) return not_registered;
        try {
            if (auto model=load_file(m,*path,nullptr)) {
                for (const auto& info : model->infos) {
                    if (!info->has_guid || (info->kind!=Dispatch && info->kind!=Interface)) continue;
                    const auto iface_key=u"Interface\\"+guid_text(info->guid);
                    const auto owner_lib=reg_get(m,iface_key+u"\\TypeLib");
                    if (owner_lib && fold_case(*owner_lib)==fold_case(guid_text(lib))) reg_delete(m,iface_key);
                }
            }
        } catch (...) { /* the registration is removed even if the file is gone */ }
        reg_delete(m,key);
        if (reg_keys(m,u"TypeLib\\"+guid_text(lib)).empty()) reg_delete(m,u"TypeLib\\"+guid_text(lib));
        return ok;
    }
    if (name=="CreateTypeLib" || name=="CreateTypeLib2") {
        const auto out=c.arg(2);
        if (!out || !c.arg(1)) return invalid;
        m.write<Va>(out,0);
        auto model=std::make_shared<Library>();
        model->syskind=Word(c.arg(0));
        if (model->syskind>3) return invalid;
        model->path=files ? files->absolute(c.wide(c.arg(1))) : c.wide(c.arg(1));
        auto lib=make_lib(m,model,true);
        m.write(out,lib->self+8);
        return ok;
    }
    if (name=="LHashValOfNameSys" || name=="LHashValOfNameSysA") {
        if (!c.arg(2)) return 0;
        Text text=name.ends_with('A') ? utf16(c.narrow(c.arg(2))) : c.wide(c.arg(2));
        Word h=0x3fa3;
        for (auto ch : fold_case(text)) h=h*37+ch;
        const Word lcid=Word(c.arg(1));
        return ((lcid&0xffff) ? (lcid&0xf)<<16 : 0)|(h%65599&0xffff);
    }
    if (name=="ClearCustData") {
        const auto data=c.arg(0);
        if (!data) return ok;
        const auto count=m.read<Word>(data);
        const auto items=m.read<Va>(data+8);
        for (Word i=0;i<count && items;++i) {
            Value v=m.read<Value>(items+40*i+16);
            owner.release(c,v);
        }
        if (items) vm.release(items);
        m.write<Word>(data,0);
        m.write<Va>(data+8,0);
        return ok;
    }
    if (name=="DispCallFunc") {
        // DispCallFunc(instance, offset, callconv, result vt, count, vts, VARIANT**, result*)
        const Va instance=c.arg(0),offset=c.arg(1),types=c.arg(5),values=c.arg(6),result=c.arg(7);
        const Short result_vt=Short(c.arg(3));
        const Word count=Word(c.arg(4));
        const auto cc=Word(c.arg(2));
        if (cc!=1 && cc!=4 && cc!=5 && cc!=2) return invalid;
        if (count && (!types || !values)) return invalid;
        Va target=offset;
        if (instance) {
            const auto vtable=m.read<Va>(instance);
            target=m.read<Va>(vtable+offset);
        }
        if (!target) return invalid;
        std::vector<Va> words;
        if (instance) words.push_back(instance);
        CallbackFp layout;
        Pending copies{vm,vm.allocate(32*(count+1),true)};
        if (!copies.address) return no_memory;
        const bool large_result=result_vt==12 || result_vt==14;
        if (large_result) words.push_back(copies.address+32*count);
        for (Word i=0;i<count;++i) {
            const auto vt=m.read<Short>(types+2*i);
            const auto v=m.read<Va>(values+8*i);
            if (!v) return invalid;
            Va word;
            if (vt==12 || vt==14) {
                std::array<std::uint8_t,24> raw;
                m.read(v,raw.data(),vt==12 ? 24 : 16);
                m.write(copies.address+32*i,raw.data(),vt==12 ? 24 : 16);
                word=copies.address+32*i;
            } else if (vt==36) word=m.read<Va>(v+8); // VT_RECORD by pointer
            else {
                word=m.read<Va>(v+8);
                const auto size=size_of(vt&0xfff);
                if (!(vt&0x6000) && size<8) word&=(Va{1}<<(8*size))-1;
                if (words.size()<4 && (vt==4 || vt==5 || vt==7))
                    layout.slot_bytes[words.size()]=std::uint8_t(vt==4 ? 4 : 8);
            }
            words.push_back(word);
        }
        if (result_vt==4 || result_vt==5 || result_vt==7) layout.result_bytes=std::uint8_t(result_vt==4 ? 4 : 8);
        const auto value=c.callback_fp(target,words,layout);
        if (result) {
            Value answer{};
            if (large_result) {
                if (result_vt==12) answer=m.read<Value>(copies.address+32*count);
                else { m.read(copies.address+32*count,&answer,16); answer.type=14; }
            } else if (result_vt!=24 && result_vt!=0) {
                answer.type=result_vt;
                const auto size=size_of(result_vt&0xfff);
                answer.payload=(result_vt&0x6000) || size>=8 ? value : value&((Va{1}<<(8*size))-1);
            }
            m.write(result,answer);
        }
        return ok;
    }
    return not_implemented;
}

Va Automation::TypeLibs::call(std::string_view name,Call& c,Va teb) {
    std::lock_guard lock(mutex);
    constexpr std::string_view prefix="AUTO.TL.";
    if (!name.starts_with(prefix)) return api(name,c);
    name.remove_prefix(prefix.size());
    const auto dot=name.find('.');
    if (dot==name.npos) return invalid;
    const auto kind=name.substr(0,dot);
    unsigned slot{};
    const auto digits=name.substr(dot+1);
    if (std::from_chars(digits.data(),digits.data()+digits.size(),slot).ec!=std::errc{}) return invalid;
    const auto self=c.arg(0);
    int iface{};
    if (kind.starts_with('L')) {
        auto lib=find(libs,self,iface);
        if (!lib) return invalid;
        if (iface==2) return lib_comp(c,lib,slot);
        if (iface==1 && slot<3) {
            if (slot==0) {
                if (const auto status=query(c.memory,lib->self,c.arg(1),c.arg(2),true,lib->writable)) return status;
                add_ref_lib(*lib);
                return ok;
            }
            return slot==1 ? add_ref_lib(*lib) : release_lib(*lib);
        }
        if (slot==0) {
            if (const auto status=query(c.memory,lib->self,c.arg(1),c.arg(2),true,lib->writable)) return status;
            add_ref_lib(*lib);
            return ok;
        }
        return lib_call(c,lib,iface,slot);
    }
    auto info=find(infos,self,iface);
    if (!info) return invalid;
    if (iface==2) return info_comp(c,info,slot);
    if (iface==1 && slot>=3) return create_info_call(c,info,slot);
    return info_call(c,info,slot,teb);
}

void Automation::bind_typelibs(const RegisterService& service) {
    auto types=std::make_shared<TypeLibs>(*this);
    auto bind=[&](const char* prefix,auto& slots) {
        for (std::size_t i=0;i<slots.size();++i) slots[i]=service(std::string(prefix)+std::to_string(i));
    };
    bind("AUTO.TL.L.",types->lib_slots);
    bind("AUTO.TL.LC.",types->clib_slots);
    bind("AUTO.TL.LT.",types->lcomp_slots);
    bind("AUTO.TL.I.",types->info_slots);
    bind("AUTO.TL.IC.",types->cinfo_slots);
    bind("AUTO.TL.IT.",types->icomp_slots);
    types->files=files_;
    types->registry=registry_;
    types->host_image=host_image_;
    typelibs_=std::move(types);
}

void Automation::bind_system(Files* files,Registry* registry,HostImage host_image) {
    files_=files;
    registry_=registry;
    host_image_=std::move(host_image);
    if (!typelibs_) return;
    typelibs_->files=files_;
    typelibs_->registry=registry_;
    typelibs_->host_image=host_image_;
}

bool Automation::typelib_supports(std::string_view name) {
    constexpr std::string_view api[]{
        "LoadTypeLib","LoadTypeLibEx","LoadRegTypeLib","RegisterTypeLib","UnRegisterTypeLib",
        "RegisterTypeLibForUser","UnRegisterTypeLibForUser","QueryPathOfRegTypeLib","CreateTypeLib",
        "CreateTypeLib2","LHashValOfNameSys","LHashValOfNameSysA","ClearCustData","DispCallFunc"
    };
    return std::ranges::find(api,name)!=std::end(api);
}

Va Automation::type_info(Memory& memory,const std::shared_ptr<typelib::Library>& library,std::size_t index) {
    return typelibs_ ? typelibs_->builtin_info(memory,library,index) : 0;
}

Va Automation::typelib_api(std::string_view name,Call& c,Va teb) {
    if (!typelibs_) return not_implemented;
    auto& t=*typelibs_;
    try {
        t.publish(c.memory);
        return t.call(name,c,teb);
    }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const std::bad_alloc&) { return no_memory; }
    catch (const FormatError&) { return cant_load; }
    catch (const FileError&) { return cant_load; }
    catch (const std::invalid_argument&) { return invalid; }
    catch (const std::out_of_range&) { return element_not_found; }
}

} // namespace transmute::win64
