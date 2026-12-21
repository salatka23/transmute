#include "win64/runtime/typelib.hpp"

#include <algorithm>
#include <cstring>
#include <map>

// MSFT type library files. Layout from independently written public format
// notes and from inspecting typelibs produced by MIDL; checked by round trips
// through our own writer. All integers are little-endian.
//
//   header (21 ints), [help string DLL], one int per typeinfo,
//   15 segment descriptors {offset, length, -1, 15}, segments, member data.
//
// Segments: typeinfo records (100 bytes each), import infos, import files,
// implemented-type references, GUID hash, GUIDs, name hash, names, strings,
// type descriptions, array descriptions, custom data, custom data GUIDs.
namespace transmute::win64::typelib {
namespace {

enum Segment { TypeInfos, ImpInfo, ImpFiles, RefTab, GuidHash, Guids, NameHash, Names, Strings,
               TypDesc, ArrayDesc, CustData, CdGuids, Reserved0, Reserved1, SegmentCount };
constexpr std::size_t header_ints=21;
constexpr std::uint32_t none=0xffffffff;

struct Reader {
    std::span<const std::uint8_t> data;
    std::array<std::pair<std::int32_t,std::int32_t>,SegmentCount> segments{};
    unsigned depth{};

    std::int32_t i32(std::size_t at) const {
        if (at+4>data.size()) throw FormatError{};
        std::int32_t v;
        std::memcpy(&v,data.data()+at,4);
        return v;
    }
    std::int16_t i16(std::size_t at) const {
        if (at+2>data.size()) throw FormatError{};
        std::int16_t v;
        std::memcpy(&v,data.data()+at,2);
        return v;
    }
    std::uint8_t u8(std::size_t at) const {
        if (at>=data.size()) throw FormatError{};
        return data[at];
    }
    std::size_t in(Segment s,std::int32_t offset,std::size_t bytes=1) const {
        const auto [base,length]=segments[s];
        if (base<0 || offset<0 || std::size_t(offset)+bytes>std::size_t(length)) throw FormatError{};
        return std::size_t(base)+std::size_t(offset);
    }
    Guid guid(std::int32_t offset) const {
        Guid g{};
        const auto at=in(Guids,offset,16);
        std::memcpy(g.data(),data.data()+at,16);
        return g;
    }
    Text ansi(std::size_t at,std::size_t length) const {
        if (at+length>data.size()) throw FormatError{};
        Text text;
        text.reserve(length);
        for (std::size_t i=0;i<length;++i) text.push_back(char16_t(data[at+i]));
        return text;
    }
    Text name(std::int32_t offset) const {
        const auto at=in(Names,offset,12);
        const auto length=u8(at+8);
        return ansi(at+12,length);
    }
    Text string(std::int32_t offset) const {
        const auto at=in(Strings,offset,2);
        const auto length=std::uint16_t(i16(at));
        return ansi(at+2,length);
    }
    Type type(std::int32_t code) {
        Type t;
        if (code<0) {
            t.vt=std::uint16_t(code&0x7fff);
            return t;
        }
        if (++depth>64) throw FormatError{};
        const auto at=in(TypDesc,code,8);
        const auto head=i32(at),payload=i32(at+4);
        t.vt=std::uint16_t(head&0x7fff);
        if (t.vt==26 || t.vt==27) t.inner=std::make_shared<Type>(type(payload)); // PTR, SAFEARRAY
        else if (t.vt==28) { // CARRAY
            const auto a=in(ArrayDesc,payload,8);
            t.inner=std::make_shared<Type>(type(i32(a)));
            const auto dims=std::uint16_t(i16(a+4));
            if (dims>64) throw FormatError{};
            for (unsigned i=0;i<dims;++i) {
                const auto b=in(ArrayDesc,payload+8+8*std::int32_t(i),8);
                t.bounds.emplace_back(std::uint32_t(i32(b)),i32(b+4));
            }
        } else if (t.vt==29) t.href=std::uint32_t(payload); // USERDEFINED
        --depth;
        return t;
    }
    // Values are inline when negative: the variant type in bits 26-30 and
    // the value in the low 26 bits. Otherwise they live in custom data.
    Variant value(std::int32_t code) const {
        Variant v;
        if (code<0) {
            v.vt=std::uint16_t((std::uint32_t(code)>>26)&0x1f);
            v.bits=std::uint32_t(code)&0x3ffffff;
            return v;
        }
        const auto at=in(CustData,code,2);
        v.vt=std::uint16_t(i16(at));
        switch (v.vt) {
        case 8: {
            const auto length=std::uint32_t(i32(at+2));
            if (length!=none) {
                if (length>(1u<<20)) throw FormatError{};
                v.text=ansi(at+6,length);
            } else v.bits=1; // a null BSTR
            break;
        }
        case 16: case 17: v.bits=u8(at+2); break;
        case 2: case 11: case 18: v.bits=std::uint16_t(i16(at+2)); break;
        case 5: case 6: case 7: case 20: case 21:
            v.bits=std::uint32_t(i32(at+2))|(std::uint64_t(std::uint32_t(i32(at+6)))<<32);
            break;
        case 0: case 1: break;
        default: v.bits=std::uint32_t(i32(at+2));
        }
        return v;
    }
    CustomData custom(std::int32_t offset) const {
        CustomData result;
        for (unsigned n=0;offset>=0 && n<4096;++n) {
            const auto at=in(CdGuids,offset,12);
            result.emplace_back(guid(i32(at)),value(i32(at+4)));
            offset=i32(at+8);
        }
        return result;
    }
};

struct Bytes {
    std::vector<std::uint8_t> data;
    std::size_t size() const { return data.size(); }
    void i32(std::int32_t v) { auto at=data.size(); data.resize(at+4); std::memcpy(&data[at],&v,4); }
    void u32(std::uint32_t v) { i32(std::int32_t(v)); }
    void i16(std::int16_t v) { auto at=data.size(); data.resize(at+2); std::memcpy(&data[at],&v,2); }
    void raw(const void* p,std::size_t n) {
        auto at=data.size();
        data.resize(at+n);
        if (n) std::memcpy(&data[at],p,n);
    }
    void pad() { while (data.size()%4) data.push_back(0x57); }
    void put(std::size_t at,std::int32_t v) { std::memcpy(&data[at],&v,4); }
};

std::string narrow(const Text& text) {
    std::string out;
    out.reserve(text.size());
    for (const auto ch : text) out.push_back(ch<256 ? char(ch) : '?');
    return out;
}

// A deterministic 16-bit name hash for the name table. Readers here do not
// depend on it; it only keeps the hash chains plausible.
std::uint16_t name_hash(const std::string& name) {
    std::uint32_t h=0x2a5f;
    for (unsigned char ch : name) {
        if (ch>='a' && ch<='z') ch-=32;
        h=(h*0x1003f)+ch;
    }
    return std::uint16_t(h^(h>>16));
}

struct Writer {
    const Library& lib;
    std::array<Bytes,SegmentCount> seg;
    std::map<Guid,std::int32_t> guids;
    std::map<std::string,std::int32_t> names;
    std::map<std::string,std::int32_t> strings;
    std::map<std::pair<std::int32_t,std::int32_t>,std::int32_t> typdescs;

    explicit Writer(const Library& l) : lib(l) {}

    std::int32_t guid(const Guid& g,std::int32_t href) {
        if (auto it=guids.find(g);it!=guids.end()) return it->second;
        auto& s=seg[Guids];
        const auto offset=std::int32_t(s.size());
        s.raw(g.data(),16);
        s.i32(href);
        s.i32(-1);
        guids.emplace(g,offset);
        return offset;
    }
    std::int32_t name(const Text& text,std::int32_t href,std::uint8_t flags) {
        auto n=narrow(text);
        if (n.size()>255) n.resize(255);
        if (auto it=names.find(n);it!=names.end()) return it->second;
        auto& s=seg[Names];
        const auto offset=std::int32_t(s.size());
        s.i32(href);
        s.i32(-1);
        s.u32(std::uint32_t(n.size())|(std::uint32_t(flags)<<8)|(std::uint32_t(name_hash(n))<<16));
        s.raw(n.data(),n.size());
        s.pad();
        names.emplace(n,offset);
        return offset;
    }
    std::int32_t string(const Text& text) {
        auto n=narrow(text);
        if (n.size()>0xffff) n.resize(0xffff);
        if (auto it=strings.find(n);it!=strings.end()) return it->second;
        auto& s=seg[Strings];
        const auto offset=std::int32_t(s.size());
        s.i16(std::int16_t(n.size()));
        s.raw(n.data(),n.size());
        s.pad();
        strings.emplace(n,offset);
        return offset;
    }
    std::int32_t optional_string(const Text& text) { return text.empty() ? -1 : string(text); }

    std::int32_t type(const Type& t) {
        const bool simple=t.vt!=26 && t.vt!=27 && t.vt!=28 && t.vt!=29;
        if (simple) return std::int32_t(0x80000000u|(std::uint32_t(t.vt)<<16)|t.vt);
        std::int32_t head=t.vt,payload{};
        if (t.vt==26 || t.vt==27) {
            const auto inner=type(t.inner ? *t.inner : Type{});
            payload=inner;
            head|=std::int32_t((inner<0 ? (0x4000|(inner&0x7fff)) : 0x7ffe)<<16);
        } else if (t.vt==28) {
            auto& a=seg[ArrayDesc];
            payload=std::int32_t(a.size());
            a.i32(type(t.inner ? *t.inner : Type{}));
            a.i16(std::int16_t(t.bounds.size()));
            a.i16(0);
            for (const auto& [count,lower] : t.bounds) { a.u32(count); a.i32(lower); }
            head|=0x7ffe<<16;
        } else {
            payload=std::int32_t(t.href);
            head|=0x7fff<<16;
        }
        const auto key=std::make_pair(head,payload);
        if (t.vt!=28) {
            if (auto it=typdescs.find(key);it!=typdescs.end()) return it->second;
        }
        auto& s=seg[TypDesc];
        const auto offset=std::int32_t(s.size());
        s.i32(head);
        s.i32(payload);
        if (t.vt!=28) typdescs.emplace(key,offset);
        return offset;
    }
    std::int32_t value(const Variant& v) {
        // Small non-negative integers fit the inline encoding.
        const bool integer=v.vt==2 || v.vt==3 || v.vt==16 || v.vt==17 || v.vt==18 || v.vt==19 ||
                           v.vt==22 || v.vt==23 || v.vt==11;
        if (integer && v.vt<32 && v.bits<0x4000000 && !(v.vt==2 && (v.bits&0x8000)) &&
            !((v.vt==3 || v.vt==22) && (v.bits&0x80000000)))
            return std::int32_t(0x80000000u|(std::uint32_t(v.vt)<<26)|std::uint32_t(v.bits));
        auto& s=seg[CustData];
        const auto offset=std::int32_t(s.size());
        s.i16(std::int16_t(v.vt));
        switch (v.vt) {
        case 8: {
            if (v.bits==1 && v.text.empty()) { s.i32(-1); break; }
            const auto n=narrow(v.text);
            s.u32(std::uint32_t(n.size()));
            s.raw(n.data(),n.size());
            break;
        }
        case 16: case 17: s.raw(&v.bits,1); break;
        case 2: case 11: case 18: s.i16(std::int16_t(v.bits)); break;
        case 5: case 6: case 7: case 20: case 21: s.raw(&v.bits,8); break;
        case 0: case 1: break;
        default: s.u32(std::uint32_t(v.bits));
        }
        s.pad();
        return offset;
    }
    std::int32_t custom(const CustomData& data) {
        std::int32_t first=-1;
        std::size_t last=0;
        for (const auto& [g,v] : data) {
            const auto gofs=guid(g,-1);
            const auto vofs=value(v);
            auto& s=seg[CdGuids];
            const auto offset=std::int32_t(s.size());
            s.i32(gofs);
            s.i32(vofs);
            s.i32(-1);
            if (first<0) first=offset;
            else s.put(last+8,offset);
            last=std::size_t(offset);
        }
        return first;
    }
};

} // namespace

std::shared_ptr<Library> read_msft(std::span<const std::uint8_t> data) {
    Reader r{data};
    if (data.size()<header_ints*4 || r.i32(0)!=0x5446534d) throw FormatError{};
    std::array<std::int32_t,header_ints> h;
    for (std::size_t i=0;i<header_ints;++i) h[i]=r.i32(i*4);
    auto lib=std::make_shared<Library>();
    const auto varflags=std::uint32_t(h[5]);
    const auto count=h[8];
    if (count<0 || count>65535) throw FormatError{};
    std::size_t at=header_ints*4;
    std::int32_t helpdll=-1;
    if (varflags&0x100) { helpdll=r.i32(at); at+=4; }
    at+=std::size_t(count)*4;
    for (auto& s : r.segments) {
        s={r.i32(at),r.i32(at+4)};
        if (s.first>=0 && (s.second<0 || std::size_t(s.first)+std::size_t(s.second)>data.size())) throw FormatError{};
        at+=16;
    }
    lib->syskind=varflags&15;
    lib->lcid=std::uint32_t(h[3]);
    lib->major=std::uint16_t(h[6]);
    lib->minor=std::uint16_t(std::uint32_t(h[6])>>16);
    lib->flags=std::uint16_t(h[7]);
    lib->help_string_context=std::uint32_t(h[10]);
    lib->help=std::uint32_t(h[11]);
    if (h[2]>=0) lib->guid=r.guid(h[2]);
    if (h[14]>=0) { lib->name=r.name(h[14]); lib->has_name=true; }
    if (h[9]>=0) { lib->doc=r.string(h[9]); lib->has_doc=true; }
    if (h[15]>=0) { lib->helpfile=r.string(h[15]); lib->has_helpfile=true; }
    if (helpdll>=0) lib->helpdll=r.string(helpdll);
    if (h[16]>=0) lib->custom=r.custom(h[16]);
    lib->dispatch=std::uint32_t(h[19]);
    const auto pointer=lib->syskind==3 ? 8u : 4u;

    // Imported type references: {flags, import file offset, GUID offset or index}.
    for (std::int32_t offset=0;r.segments[ImpInfo].first>=0 && offset+12<=r.segments[ImpInfo].second;offset+=12) {
        const auto a=r.in(ImpInfo,offset,12);
        Import imp;
        const auto flags=std::uint32_t(r.i32(a));
        const auto file=r.i32(a+4);
        imp.kind=flags>>24;
        imp.by_guid=flags&0x10000;
        if (imp.by_guid) imp.type=r.guid(r.i32(a+8));
        else imp.index=std::uint32_t(r.i32(a+8));
        const auto f=r.in(ImpFiles,file,14);
        imp.lib=r.guid(r.i32(f));
        imp.lcid=std::uint32_t(r.i32(f+4));
        const auto version=std::uint32_t(r.i32(f+8));
        imp.major=std::uint16_t(version);
        imp.minor=std::uint16_t(version>>16);
        const auto length=std::uint16_t(r.i16(f+12))>>2;
        imp.file=r.ansi(f+14,length);
        lib->imports.push_back(imp);
    }

    for (std::int32_t i=0;i<count;++i) {
        const auto b=r.in(TypeInfos,i*100,100);
        auto info=std::make_shared<Info>();
        const auto typekind=std::uint32_t(r.i32(b));
        info->kind=typekind&15;
        info->align=std::uint16_t((typekind>>11)&31);
        const auto members=r.i32(b+4);
        const auto elements=std::uint32_t(r.i32(b+24));
        const auto nfuncs=elements&0xffff,nvars=elements>>16;
        if (r.i32(b+44)>=0) { info->guid=r.guid(r.i32(b+44)); info->has_guid=true; }
        info->flags=std::uint16_t(r.i32(b+48));
        info->name=r.name(r.i32(b+52));
        const auto version=std::uint32_t(r.i32(b+56));
        info->major=std::uint16_t(version);
        info->minor=std::uint16_t(version>>16);
        if (r.i32(b+60)>=0) info->doc=r.string(r.i32(b+60));
        info->help_string_context=std::uint32_t(r.i32(b+64));
        info->help=std::uint32_t(r.i32(b+68));
        if (r.i32(b+72)>=0) info->custom=r.custom(r.i32(b+72));
        const auto impls=std::uint16_t(r.i16(b+76));
        info->vft=std::uint16_t(std::uint32_t(std::uint16_t(r.i16(b+78)))*8/pointer);
        info->size=std::uint32_t(r.i32(b+80));
        const auto datatype=r.i32(b+84);
        if (info->kind==5) { // coclass: chain of references
            for (std::int32_t ref=datatype,n=0;ref>=0 && n<impls;++n) {
                const auto a=r.in(RefTab,ref,16);
                Impl impl{std::uint32_t(r.i32(a)),r.i32(a+4),{}};
                if (r.i32(a+8)>=0) impl.custom=r.custom(r.i32(a+8));
                info->impls.push_back(std::move(impl));
                ref=r.i32(a+12);
            }
        } else if (info->kind==3 || info->kind==4) {
            if (impls && datatype!=-1) info->impls.push_back({std::uint32_t(datatype),0,{}});
            else if (info->kind==4 && lib->dispatch!=none) info->impls.push_back({lib->dispatch,0,{}});
        } else if (info->kind==6) info->alias=r.type(datatype);
        else if (info->kind==2 && datatype>=0) info->dll=r.string(datatype);
        if (nfuncs+nvars && members>=0) {
            const auto infolen=r.i32(std::size_t(members));
            if (infolen<0) throw FormatError{};
            const auto records=std::size_t(members)+4;
            const auto total=nfuncs+nvars;
            const auto ids=records+std::size_t(infolen);
            const auto name_list=ids+4*total;
            const auto offsets=name_list+4*total;
            for (std::uint32_t k=0;k<total;++k) {
                const auto rec=records+std::size_t(r.i32(offsets+4*k));
                const auto memid=r.i32(ids+4*k);
                const auto nameofs=r.i32(name_list+4*k);
                const auto size=std::uint32_t(r.i32(rec))&0xffff;
                if (k<nfuncs) {
                    Func f;
                    f.memid=memid;
                    if (nameofs>=0) f.name=r.name(nameofs);
                    f.result=r.type(r.i32(rec+4));
                    f.flags=std::uint16_t(r.i32(rec+8));
                    f.vft=std::int16_t(std::int32_t(std::uint16_t(r.i16(rec+12))&~1u)*8/std::int32_t(pointer));
                    const auto fkccic=std::uint32_t(r.i32(rec+16));
                    f.funckind=fkccic&7;
                    f.invkind=(fkccic>>3)&15;
                    f.callconv=(fkccic>>8)&15;
                    const auto nargs=std::uint16_t(r.i16(rec+20));
                    f.optional=r.i16(rec+22);
                    const bool defaults=fkccic&0x1000;
                    const auto fixed=24u+12u*nargs+(defaults ? 4u*nargs : 0u);
                    if (size<fixed) throw FormatError{};
                    const auto nopt=(size-fixed)/4;
                    auto opt=[&](unsigned index,std::int32_t fallback) {
                        return index<nopt ? r.i32(rec+24+4*index) : fallback;
                    };
                    f.help=std::uint32_t(opt(0,0));
                    if (opt(1,-1)>=0) f.doc=r.string(opt(1,-1));
                    const auto entry=opt(2,-1);
                    if (info->kind==2 && entry!=-1) {
                        f.has_entry=true;
                        if (fkccic&0x2000) { f.entry_ordinal=true; f.ordinal=std::uint16_t(entry); }
                        else if (entry>=0) f.entry=r.string(entry);
                    }
                    f.help_string_context=std::uint32_t(opt(5,0));
                    if ((fkccic&0x80) && opt(6,-1)>=0) f.custom=r.custom(opt(6,-1));
                    const auto params=rec+size-12u*nargs;
                    const auto fallbacks=params-4u*nargs;
                    for (unsigned j=0;j<nargs;++j) {
                        const auto p=params+12*j;
                        Param param;
                        param.type=r.type(r.i32(p));
                        if (r.i32(p+4)>=0) { param.name=r.name(r.i32(p+4)); param.named=true; }
                        param.flags=std::uint16_t(r.i32(p+8));
                        if (defaults && (param.flags&0x20)) param.fallback=r.value(r.i32(fallbacks+4*j));
                        if ((fkccic&0x80) && opt(7+j,-1)>=0) param.custom=r.custom(opt(7+j,-1));
                        f.params.push_back(std::move(param));
                    }
                    info->funcs.push_back(std::move(f));
                } else {
                    Var v;
                    v.memid=memid;
                    if (nameofs>=0) v.name=r.name(nameofs);
                    v.type=r.type(r.i32(rec+4));
                    v.flags=std::uint16_t(r.i32(rec+8));
                    v.kind=std::uint16_t(r.i16(rec+12));
                    const auto value=r.i32(rec+16);
                    if (v.kind==2) v.value=r.value(value); // VAR_CONST
                    else v.offset=std::uint32_t(value);
                    const auto nopt=size>20 ? (size-20)/4 : 0;
                    auto opt=[&](unsigned index,std::int32_t fallback) {
                        return index<nopt ? r.i32(rec+20+4*index) : fallback;
                    };
                    v.help=std::uint32_t(opt(0,0));
                    if (opt(1,-1)>=0) v.doc=r.string(opt(1,-1));
                    if (opt(3,-1)>=0) v.custom=r.custom(opt(3,-1));
                    v.help_string_context=std::uint32_t(opt(4,0));
                    info->vars.push_back(std::move(v));
                }
            }
        }
        lib->infos.push_back(std::move(info));
    }
    return lib;
}

std::vector<std::uint8_t> write_msft(const Library& lib) {
    Writer w(lib);
    const auto count=lib.infos.size();
    const auto pointer=lib.syskind==3 ? 8u : 4u;
    const auto libguid=w.guid(lib.guid,-2);
    const auto libname=w.name(lib.name,-1,0);
    // Import files and infos.
    std::map<std::pair<Guid,std::uint32_t>,std::int32_t> files;
    for (std::size_t i=0;i<lib.imports.size();++i) {
        const auto& imp=lib.imports[i];
        std::int32_t file;
        const auto key=std::make_pair(imp.lib,std::uint32_t(imp.major)|(std::uint32_t(imp.minor)<<16));
        if (auto it=files.find(key);it!=files.end()) file=it->second;
        else {
            auto& s=w.seg[ImpFiles];
            file=std::int32_t(s.size());
            const auto gofs=w.guid(imp.lib,file|2);
            const auto n=narrow(imp.file);
            s.i32(gofs);
            s.u32(imp.lcid);
            s.u32(key.second);
            s.i16(std::int16_t((n.size()<<2)|1));
            s.raw(n.data(),n.size());
            s.pad();
            files.emplace(key,file);
        }
        auto& s=w.seg[ImpInfo];
        s.u32((imp.kind<<24)|(imp.by_guid ? 0x10000u : 0u)|1u);
        s.i32(file);
        s.i32(imp.by_guid ? w.guid(imp.type,std::int32_t(import_href(i))) : std::int32_t(imp.index));
    }
    std::vector<std::array<std::int32_t,25>> records(count);
    std::vector<Bytes> members(count);
    for (std::size_t i=0;i<count;++i) {
        const auto& info=*lib.infos[i];
        auto& t=records[i];
        t.fill(0);
        const auto href=std::int32_t(local_href(i));
        const unsigned align=std::max<unsigned>(1,info.align);
        const unsigned shape=align<=1 ? 0x200 : align==2 ? 0x80 : align==4 ? 0x100 : 0x200;
        const bool dual=info.kind==4 && (info.flags&0x40);
        t[0]=std::int32_t(info.kind|0x20|(dual ? 0x10u : 0u)|shape|((align&31)<<11)|(std::uint32_t(i)<<16));
        t[1]=-1;
        t[3]=-1;
        t[4]=3;
        t[6]=std::int32_t(info.funcs.size()|(info.vars.size()<<16));
        t[11]=info.has_guid ? w.guid(info.guid,href) : -1;
        t[12]=info.flags;
        t[13]=w.name(info.name,href,0x38);
        t[14]=std::int32_t(info.major|(std::uint32_t(info.minor)<<16));
        t[15]=w.optional_string(info.doc);
        t[16]=std::int32_t(info.help_string_context);
        t[17]=std::int32_t(info.help);
        t[18]=w.custom(info.custom);
        const auto vft=std::uint32_t(info.vft)*pointer/8;
        t[19]=std::int32_t(std::uint32_t(info.impls.size())|(vft<<16)); // cImplTypes, cbSizeVft
        t[20]=std::int32_t(info.size);
        t[21]=-1;
        t[24]=-1;
        if (info.kind==5) {
            std::int32_t first=-1;
            std::size_t last=0;
            for (const auto& impl : info.impls) {
                auto& s=w.seg[RefTab];
                const auto offset=std::int32_t(s.size());
                s.u32(impl.href);
                s.i32(impl.flags);
                s.i32(w.custom(impl.custom));
                s.i32(-1);
                if (first<0) first=offset;
                else s.put(last+12,offset);
                last=std::size_t(offset);
            }
            t[21]=first;
        } else if ((info.kind==3 || info.kind==4) && !info.impls.empty()) t[21]=std::int32_t(info.impls[0].href);
        else if (info.kind==6) t[21]=w.type(info.alias);
        else if (info.kind==2) t[21]=info.dll.empty() ? -1 : w.string(info.dll);

        // Member records.
        Bytes rec;
        std::vector<std::int32_t> ids,member_names,offsets;
        for (std::size_t k=0;k<info.funcs.size();++k) {
            const auto& f=info.funcs[k];
            const auto start=rec.size();
            offsets.push_back(std::int32_t(start));
            ids.push_back(f.memid);
            member_names.push_back(f.name.empty() ? -1 : w.name(f.name,href,0x10));
            const auto nargs=f.params.size();
            bool defaults=false,retval=false,custom=!f.custom.empty();
            for (const auto& p : f.params) {
                defaults|=(p.flags&0x20) && p.fallback;
                retval|=(p.flags&8)!=0;
                custom|=!p.custom.empty();
            }
            std::vector<std::int32_t> opt{std::int32_t(f.help),w.optional_string(f.doc),-1,-1,-1,
                                          std::int32_t(f.help_string_context)};
            if (f.has_entry) opt[2]=f.entry_ordinal ? std::int32_t(f.ordinal) : w.string(f.entry);
            if (custom) {
                opt.push_back(w.custom(f.custom));
                for (const auto& p : f.params) opt.push_back(w.custom(p.custom));
            } else {
                constexpr std::int32_t unset[]{0,-1,-1,-1,-1,0};
                while (!opt.empty() && opt.back()==unset[opt.size()-1]) opt.pop_back();
            }
            const auto size=24+4*opt.size()+(defaults ? 4*nargs : 0)+12*nargs;
            rec.u32(std::uint32_t(size)|(std::uint32_t(k)<<16));
            rec.i32(w.type(f.result));
            rec.u32(f.flags);
            rec.i16(std::int16_t(std::int32_t(f.vft)*std::int32_t(pointer)/8));
            rec.i16(std::int16_t(88+32*nargs));
            std::uint32_t fkccic=(f.funckind&7)|((f.invkind&15)<<3)|((f.callconv&15)<<8);
            if (defaults) fkccic|=0x1000;
            if (custom) fkccic|=0x80;
            if (f.has_entry && f.entry_ordinal) fkccic|=0x2000;
            if (retval) fkccic|=0x4000;
            rec.u32(fkccic|(std::uint32_t(k)<<16));
            rec.i16(std::int16_t(nargs));
            rec.i16(f.optional);
            for (const auto v : opt) rec.i32(v);
            if (defaults)
                for (const auto& p : f.params) rec.i32((p.flags&0x20) && p.fallback ? w.value(*p.fallback) : -1);
            for (const auto& p : f.params) {
                rec.i32(w.type(p.type));
                rec.i32(p.named ? w.name(p.name,href,0x10) : -1);
                rec.u32(p.flags);
            }
        }
        for (std::size_t k=0;k<info.vars.size();++k) {
            const auto& v=info.vars[k];
            offsets.push_back(std::int32_t(rec.size()));
            ids.push_back(v.memid);
            member_names.push_back(v.name.empty() ? -1 : w.name(v.name,href,0x10));
            std::vector<std::int32_t> opt{std::int32_t(v.help),w.optional_string(v.doc),-1,
                                          w.custom(v.custom),std::int32_t(v.help_string_context)};
            constexpr std::int32_t unset[]{0,-1,-1,-1,0};
            while (!opt.empty() && opt.back()==unset[opt.size()-1]) opt.pop_back();
            rec.u32(std::uint32_t(20+4*opt.size())|(std::uint32_t(info.funcs.size()+k)<<16));
            rec.i32(w.type(v.type));
            rec.u32(v.flags);
            rec.i16(std::int16_t(v.kind));
            rec.i16(64);
            rec.i32(v.kind==2 ? w.value(v.value) : std::int32_t(v.offset));
            for (const auto o : opt) rec.i32(o);
        }
        if (!ids.empty()) {
            auto& m=members[i];
            m.i32(std::int32_t(rec.size()));
            m.raw(rec.data.data(),rec.size());
            for (const auto v : ids) m.i32(v);
            for (const auto v : member_names) m.i32(v);
            for (const auto v : offsets) m.i32(v);
        }
        t[2]=std::int32_t(64*info.funcs.size()+52*info.vars.size());
        t[3]=ids.empty() ? -1 : std::int32_t(rec.size());
    }
    const auto doc=lib.has_doc || !lib.doc.empty() ? w.string(lib.doc) : -1;
    const auto helpfile=lib.has_helpfile || !lib.helpfile.empty() ? w.string(lib.helpfile) : -1;
    const auto helpdll=lib.helpdll.empty() ? -1 : w.string(lib.helpdll);
    const auto libcustom=w.custom(lib.custom);
    // Hash tables: empty buckets.
    for (int k=0;k<32;++k) w.seg[GuidHash].i32(-1);
    for (int k=0;k<128;++k) w.seg[NameHash].i32(-1);
    for (const auto& t : records) for (const auto v : t) w.seg[TypeInfos].i32(v);

    Bytes out;
    const std::uint32_t varflags=lib.syskind|0x40|(helpdll>=0 ? 0x100u : 0u)|(helpfile>=0 ? 0x10u : 0u);
    std::uint32_t name_chars=0;
    for (const auto& [n,o] : w.names) name_chars+=std::uint32_t(n.size());
    const std::int32_t header[header_ints]{
        0x5446534d,0x00010002,libguid,std::int32_t(lib.lcid),0,std::int32_t(varflags),
        std::int32_t(lib.major|(std::uint32_t(lib.minor)<<16)),lib.flags,std::int32_t(count),
        doc,std::int32_t(lib.help_string_context),std::int32_t(lib.help),std::int32_t(w.names.size()),
        std::int32_t(name_chars),libname,helpfile,libcustom,0x20,0x80,std::int32_t(lib.dispatch),
        std::int32_t(lib.imports.size())};
    for (const auto v : header) out.i32(v);
    if (helpdll>=0) out.i32(helpdll);
    for (std::size_t i=0;i<count;++i) out.i32(std::int32_t(local_href(i)));
    const auto directory=out.size();
    for (int k=0;k<SegmentCount;++k) { out.i32(-1); out.i32(0); out.i32(-1); out.i32(15); }
    for (int k=0;k<SegmentCount;++k) {
        auto& s=w.seg[k];
        if (!s.size()) continue;
        out.put(directory+16*std::size_t(k),std::int32_t(out.size()));
        out.put(directory+16*std::size_t(k)+4,std::int32_t(s.size()));
        out.raw(s.data.data(),s.size());
    }
    // Member data follows the segments; patch each typeinfo's offset.
    std::int32_t base{};
    std::memcpy(&base,out.data.data()+directory,4);
    for (std::size_t i=0;base>=0 && i<count;++i) {
        out.put(std::size_t(base)+100*i+4,std::int32_t(out.size()));
        out.raw(members[i].data.data(),members[i].size());
    }
    return std::move(out.data);
}

} // namespace transmute::win64::typelib
