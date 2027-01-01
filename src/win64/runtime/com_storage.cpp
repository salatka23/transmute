#include "win64/runtime/com.hpp"
#include "win64/runtime/com_file.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <vector>

// Structured storage: compound files ([MS-CFB]) and simple property sets
// ([MS-OLEPS]). A document is held as an in-memory element tree. It is read
// once when opened and written back as a version 3 compound file whenever
// a direct-mode stream or storage is released or committed, or when a
// transacted root commits.
// https://learn.microsoft.com/windows/win32/stg/structured-storage-start-page

namespace transmute::win64 {
namespace {
using Word=std::uint32_t;
using Guid=std::array<std::uint8_t,16>;
using Bytes=std::vector<std::uint8_t>;

constexpr Guid make_guid(Word a,std::uint16_t b,std::uint16_t c,std::array<std::uint8_t,8> d) {
    return {std::uint8_t(a),std::uint8_t(a>>8),std::uint8_t(a>>16),std::uint8_t(a>>24),
            std::uint8_t(b),std::uint8_t(b>>8),std::uint8_t(c),std::uint8_t(c>>8),
            d[0],d[1],d[2],d[3],d[4],d[5],d[6],d[7]};
}
constexpr Guid ole_iid(Word a) { return make_guid(a,0,0,{0xc0,0,0,0,0,0,0,0x46}); }
constexpr Guid iid_unknown=ole_iid(0), iid_lockbytes=ole_iid(0xa), iid_storage=ole_iid(0xb),
    iid_stream=ole_iid(0xc), iid_enumstatstg=ole_iid(0xd), iid_propstg=ole_iid(0x138),
    iid_enumprop=ole_iid(0x139), iid_propset=ole_iid(0x13a), iid_enumset=ole_iid(0x13b);
constexpr Guid iid_sequential=make_guid(0x0c733a30,0x2a1c,0x11ce,{0xad,0xe5,0,0xaa,0,0x44,0x77,0x3d});
constexpr Guid iid_writerlock=make_guid(0x0e6d4d92,0x6738,0x11cf,{0x96,0x08,0x00,0xaa,0x00,0x68,0x0d,0xb4});
constexpr Guid fmtid_summary=make_guid(0xf29f85e0,0x4ff9,0x1068,{0xab,0x91,0x08,0x00,0x2b,0x27,0xb3,0xd9});
constexpr Guid fmtid_docsummary=make_guid(0xd5cdd502,0x2e9c,0x101b,{0x93,0x97,0x08,0x00,0x2b,0x2c,0xf9,0xae});
constexpr Guid fmtid_user=make_guid(0xd5cdd505,0x2e9c,0x101b,{0x93,0x97,0x08,0x00,0x2b,0x2c,0xf9,0xae});

constexpr Word s_ok=0, s_false=1, e_notimpl=0x80004001, e_nointerface=0x80004002, e_pointer=0x80004003,
    e_invalidarg=0x80070057;
constexpr Word stg_invalidfunction=0x80030001, stg_filenotfound=0x80030002, stg_accessdenied=0x80030005,
    stg_insufficientmemory=0x80030008, stg_invalidpointer=0x80030009,
    stg_filealreadyexists=0x80030050, stg_invalidparameter=0x80030057, stg_mediumfull=0x80030070,
    stg_invalidheader=0x800300fb, stg_invalidname=0x800300fc, stg_invalidflag=0x800300ff,
    stg_reverted=0x80030102, stg_docfilecorrupt=0x80030109;

constexpr Word stgm_access=3, stgm_share=0x70, stgm_exclusive=0x10, stgm_deny_write=0x20,
    stgm_create=0x1000, stgm_transacted=0x10000, stgm_convert=0x20000, stgm_priority=0x40000,
    stgm_deleteonrelease=0x4000000, stgm_simple=0x8000000;
constexpr Word stgm_known=0x73|stgm_create|stgm_transacted|stgm_convert|stgm_priority|0x100000|0x200000|
    0x400000|stgm_deleteonrelease|stgm_simple;

constexpr Word endofchain=0xfffffffe, freesect=0xffffffff, fatsect=0xfffffffd, difsect=0xfffffffc,
    nostream=0xffffffff, maxregsect=0xfffffffa;
constexpr std::array<std::uint8_t,8> signature{0xd0,0xcf,0x11,0xe0,0xa1,0xb1,0x1a,0xe1};
constexpr std::size_t mini_cutoff=4096;
constexpr std::uint16_t cp_unicode=1200;
constexpr Word propsetflag_nonsimple=1, propsetflag_ansi=2, propsetflag_case=8;

struct StgError { Word code; };

std::uint64_t filetime_now() {
    const auto t=std::chrono::system_clock::now().time_since_epoch();
    return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t).count()/100)+116444736000000000ull;
}

char16_t upper(char16_t c) {
    if (c>=u'a' && c<=u'z') return char16_t(c-32);
    if (c>=0xe0 && c<=0xfe && c!=0xf7) return char16_t(c-32);
    return c;
}
std::u16string fold(std::u16string_view s) {
    std::u16string r(s);
    for (auto& c : r) c=upper(c);
    return r;
}
// [MS-CFB] 2.6.4: shorter names sort first, then a case-insensitive comparison.
bool cfb_less(const std::u16string& a,const std::u16string& b) {
    if (a.size()!=b.size()) return a.size()<b.size();
    return fold(a)<fold(b);
}
std::u16string widen(std::string_view s) { return {s.begin(),s.end()}; }
std::string narrow(std::u16string_view s) {
    std::string r;
    for (const auto c : s) r+=c<0x100 ? char(c) : '?';
    return r;
}

template<class T> T get(const Bytes& b,std::size_t at) {
    if (at>b.size() || b.size()-at<sizeof(T)) throw StgError{stg_docfilecorrupt};
    T v;
    std::memcpy(&v,b.data()+at,sizeof v);
    return v;
}
template<class T> void put(Bytes& b,std::size_t at,T v) { std::memcpy(b.data()+at,&v,sizeof v); }
template<class T> void append(Bytes& b,T v) {
    const auto at=b.size();
    b.resize(at+sizeof v);
    put(b,at,v);
}
void pad4(Bytes& b) { b.resize((b.size()+3)&~std::size_t(3)); }

struct Node {
    std::u16string name;
    std::uint8_t type{1}; // 1 storage, 2 stream, 5 root
    Guid clsid{};
    Word state{};
    std::uint64_t created{},modified{};
    Bytes data;
    std::vector<std::shared_ptr<Node>> children;
    bool removed{};
    unsigned opens{};

    std::shared_ptr<Node> find(std::u16string_view key) const {
        const auto wanted=fold(key);
        for (const auto& child : children) if (fold(child->name)==wanted) return child;
        return {};
    }
};

void mark_removed(Node& node) {
    node.removed=true;
    for (const auto& child : node.children) mark_removed(*child);
}

std::shared_ptr<Node> clone_tree(const Node& node) {
    auto copy=std::make_shared<Node>();
    copy->name=node.name;
    copy->type=node.type;
    copy->clsid=node.clsid;
    copy->state=node.state;
    copy->created=node.created;
    copy->modified=node.modified;
    copy->data=node.data;
    for (const auto& child : node.children) copy->children.push_back(clone_tree(*child));
    return copy;
}

// Return a transacted storage to its last commit, keeping its identity.
void restore(Node& node,const Node& snapshot) {
    for (const auto& child : node.children) mark_removed(*child);
    const auto copy=clone_tree(snapshot);
    node.children=copy->children;
    node.clsid=copy->clsid;
    node.state=copy->state;
    node.created=copy->created;
    node.modified=copy->modified;
}

void detach(Node& parent,const std::shared_ptr<Node>& child) {
    std::erase(parent.children,child);
    mark_removed(*child);
}

bool is_cfb(const Bytes& bytes) {
    return bytes.size()>=512 && std::equal(signature.begin(),signature.end(),bytes.begin());
}

// https://learn.microsoft.com/openspecs/windows_protocols/ms-cfb
std::shared_ptr<Node> read_cfb(const Bytes& file) {
    if (!is_cfb(file)) throw StgError{stg_filealreadyexists};
    const auto major=get<std::uint16_t>(file,26), order=get<std::uint16_t>(file,28);
    const auto shift=get<std::uint16_t>(file,30), mini_shift=get<std::uint16_t>(file,32);
    if (order!=0xfffe || !((major==3 && shift==9) || (major==4 && shift==12)) || mini_shift!=6)
        throw StgError{stg_invalidheader};
    const std::size_t sector=std::size_t(1)<<shift;
    const auto available=file.size()/sector+1;
    auto sector_offset=[&](Word index) {
        if (index>=available) throw StgError{stg_docfilecorrupt};
        return (std::size_t(index)+1)*sector;
    };
    std::vector<Word> difat;
    for (unsigned i=0;i<109;++i) difat.push_back(get<Word>(file,76+4*i));
    Word next=get<Word>(file,68);
    for (std::size_t n=0;next<maxregsect;++n) {
        if (n>available) throw StgError{stg_docfilecorrupt};
        const auto at=sector_offset(next);
        for (std::size_t i=0;i+1<sector/4;++i) difat.push_back(get<Word>(file,at+4*i));
        next=get<Word>(file,at+sector-4);
    }
    const auto fat_sectors=get<Word>(file,44);
    std::vector<Word> fat;
    Word used{};
    for (const auto index : difat) {
        if (index>=maxregsect) continue;
        if (used++>=fat_sectors) break;
        const auto at=sector_offset(index);
        for (std::size_t i=0;i<sector/4;++i) fat.push_back(get<Word>(file,at+4*i));
    }
    auto chain=[](Word start,const std::vector<Word>& table) {
        std::vector<Word> out;
        while (start<maxregsect) {
            if (start>=table.size() || out.size()>table.size()) throw StgError{stg_docfilecorrupt};
            out.push_back(start);
            start=table[start];
        }
        return out;
    };
    auto read_chain=[&](Word start,std::size_t limit) {
        Bytes out;
        for (const auto index : chain(start,fat)) {
            if (out.size()>=limit) break;
            const auto at=(std::size_t(index)+1)*sector;
            const auto old=out.size();
            out.resize(old+sector);
            if (at<file.size()) std::memcpy(out.data()+old,file.data()+at,std::min(sector,file.size()-at));
        }
        return out;
    };
    const auto directory=read_chain(get<Word>(file,48),SIZE_MAX);
    const auto entries=directory.size()/128;
    if (!entries || directory[66]!=5) throw StgError{stg_docfilecorrupt};
    std::vector<Word> minifat;
    if (get<Word>(file,60)<maxregsect) {
        const auto raw=read_chain(get<Word>(file,60),SIZE_MAX);
        for (std::size_t i=0;i+4<=raw.size();i+=4) minifat.push_back(get<Word>(raw,i));
    }
    const std::size_t cutoff=get<Word>(file,56);
    auto mask=[&](std::uint64_t size) { return major==3 ? size&0xffffffffu : size; };
    const auto root_size=mask(get<std::uint64_t>(directory,120));
    const auto ministream=root_size ? read_chain(get<Word>(directory,116),root_size) : Bytes{};
    auto read_stream=[&](Word start,std::uint64_t size) {
        Bytes out;
        if (!size) return out;
        if (size>file.size()) throw StgError{stg_docfilecorrupt};
        if (size<cutoff) {
            for (const auto index : chain(start,minifat)) {
                if (out.size()>=size) break;
                const auto at=std::size_t(index)*64;
                const auto old=out.size();
                out.resize(old+64);
                if (at<ministream.size()) std::memcpy(out.data()+old,ministream.data()+at,std::min<std::size_t>(64,ministream.size()-at));
            }
        } else out=read_chain(start,size);
        out.resize(size);
        return out;
    };
    std::vector<bool> visited(entries);
    auto load=[&](Node& entry,std::size_t at) {
        const auto bytes=get<std::uint16_t>(directory,at+64);
        const unsigned chars=bytes>=2 ? std::min<unsigned>(bytes/2-1,31) : 0;
        for (unsigned i=0;i<chars;++i) entry.name+=char16_t(get<std::uint16_t>(directory,at+2*i));
        entry.type=directory[at+66];
        std::memcpy(entry.clsid.data(),directory.data()+at+80,16);
        entry.state=get<Word>(directory,at+96);
        entry.created=get<std::uint64_t>(directory,at+100);
        entry.modified=get<std::uint64_t>(directory,at+108);
    };
    std::function<void(Word,Node&,unsigned)> siblings=[&](Word id,Node& parent,unsigned depth) {
        if (id==nostream) return;
        if (id>=entries || visited[id] || depth>entries) throw StgError{stg_docfilecorrupt};
        visited[id]=true;
        const auto at=std::size_t(id)*128;
        siblings(get<Word>(directory,at+68),parent,depth+1);
        auto node=std::make_shared<Node>();
        load(*node,at);
        if (node->type==2) node->data=read_stream(get<Word>(directory,at+116),mask(get<std::uint64_t>(directory,at+120)));
        else if (node->type==1) siblings(get<Word>(directory,at+76),*node,depth+1);
        if (node->type==1 || node->type==2) parent.children.push_back(node);
        siblings(get<Word>(directory,at+72),parent,depth+1);
    };
    auto root=std::make_shared<Node>();
    load(*root,0);
    root->type=5;
    visited[0]=true;
    siblings(get<Word>(directory,76),*root,0);
    return root;
}

Bytes write_cfb(const Node& root) {
    constexpr std::size_t sector=512;
    struct Entry {
        const Node* node;
        Word left{nostream},right{nostream},child{nostream};
        std::uint8_t color{1};
        Word start{endofchain};
        std::uint64_t size{};
    };
    std::vector<Entry> entries{{&root}};
    // Middle splits keep every level but the last full. Colouring that last
    // level red gives a valid red-black tree ([MS-CFB] 2.6.4).
    std::function<Word(const Node&)> tree=[&](const Node& storage) -> Word {
        std::vector<const Node*> kids;
        for (const auto& child : storage.children) kids.push_back(child.get());
        std::sort(kids.begin(),kids.end(),[](const Node* a,const Node* b) { return cfb_less(a->name,b->name); });
        if (kids.empty()) return nostream;
        unsigned height=0;
        while ((std::size_t(1)<<height)-1<kids.size()) ++height;
        std::function<Word(std::size_t,std::size_t,unsigned)> make=[&](std::size_t lo,std::size_t hi,unsigned depth) -> Word {
            if (lo>=hi) return nostream;
            const auto middle=lo+(hi-lo)/2;
            const auto id=Word(entries.size());
            entries.push_back({kids[middle]});
            entries[id].color=depth+1==height && height>1 ? 0 : 1;
            const auto left=make(lo,middle,depth+1);
            const auto right=make(middle+1,hi,depth+1);
            entries[id].left=left;
            entries[id].right=right;
            if (kids[middle]->type!=2) {
                const auto child=tree(*kids[middle]);
                entries[id].child=child;
            }
            return id;
        };
        return make(0,kids.size(),0);
    };
    entries[0].child=tree(root);

    Bytes mini;
    std::vector<Word> minifat;
    std::vector<std::size_t> large;
    for (std::size_t i=1;i<entries.size();++i) {
        auto& e=entries[i];
        if (e.node->type!=2) { e.start=0; continue; }
        e.size=e.node->data.size();
        if (!e.size) { e.start=endofchain; continue; }
        if (e.size>=mini_cutoff) { large.push_back(i); continue; }
        e.start=Word(minifat.size());
        const auto count=(e.size+63)/64;
        for (std::size_t k=0;k<count;++k) minifat.push_back(k+1<count ? Word(e.start+k+1) : endofchain);
        mini.insert(mini.end(),e.node->data.begin(),e.node->data.end());
        mini.resize((mini.size()+63)&~std::size_t(63));
    }
    auto sectors=[](std::size_t bytes) { return (bytes+sector-1)/sector; };
    const auto dir_sectors=sectors(entries.size()*128);
    const auto minifat_sectors=sectors(minifat.size()*4);
    const auto mini_sectors=sectors(mini.size());
    std::size_t large_sectors{};
    for (const auto i : large) large_sectors+=sectors(entries[i].size);
    const auto other=dir_sectors+minifat_sectors+mini_sectors+large_sectors;
    std::size_t fat=1,difat=0;
    for (;;) {
        const auto total=other+fat+difat;
        const auto need=(total+127)/128;
        const auto need_difat=need>109 ? (need-109+126)/127 : 0;
        if (need==fat && need_difat==difat) break;
        fat=std::max(fat,need);
        difat=need_difat;
    }
    const auto total=other+fat+difat;
    std::vector<Word> table(fat*128,freesect);
    for (std::size_t i=0;i<fat;++i) table[i]=fatsect;
    for (std::size_t i=0;i<difat;++i) table[fat+i]=difsect;
    std::size_t cursor=fat+difat;
    auto run=[&](std::size_t count) {
        const auto start=cursor;
        for (std::size_t i=0;i<count;++i) table[cursor+i]=i+1<count ? Word(cursor+i+1) : endofchain;
        cursor+=count;
        return count ? Word(start) : endofchain;
    };
    const auto dir_start=run(dir_sectors);
    const auto minifat_start=run(minifat_sectors);
    const auto mini_start=run(mini_sectors);
    entries[0].start=mini.empty() ? endofchain : mini_start;
    entries[0].size=mini.size();
    for (const auto i : large) entries[i].start=run(sectors(entries[i].size));

    Bytes out((total+1)*sector);
    std::copy(signature.begin(),signature.end(),out.begin());
    put<std::uint16_t>(out,24,0x3e);
    put<std::uint16_t>(out,26,3);
    put<std::uint16_t>(out,28,0xfffe);
    put<std::uint16_t>(out,30,9);
    put<std::uint16_t>(out,32,6);
    put<Word>(out,44,Word(fat));
    put<Word>(out,48,dir_start);
    put<Word>(out,56,Word(mini_cutoff));
    put<Word>(out,60,minifat_start);
    put<Word>(out,64,Word(minifat_sectors));
    put<Word>(out,68,difat ? Word(fat) : endofchain);
    put<Word>(out,72,Word(difat));
    for (std::size_t i=0;i<109;++i) put<Word>(out,76+4*i,i<fat ? Word(i) : freesect);
    auto at=[&](std::size_t index) { return (index+1)*sector; };
    for (std::size_t i=0;i<table.size();++i) put<Word>(out,at(i/128)+4*(i%128),table[i]);
    for (std::size_t d=0;d<difat;++d) {
        const auto base=at(fat+d);
        for (std::size_t k=0;k<127;++k) {
            const auto index=109+d*127+k;
            put<Word>(out,base+4*k,index<fat ? Word(index) : freesect);
        }
        put<Word>(out,base+508,d+1<difat ? Word(fat+d+1) : endofchain);
    }
    for (std::size_t i=0;i<dir_sectors*4;++i) {
        const auto base=at(dir_start)+i*128;
        if (i>=entries.size()) {
            put<Word>(out,base+68,nostream);
            put<Word>(out,base+72,nostream);
            put<Word>(out,base+76,nostream);
            continue;
        }
        const auto& e=entries[i];
        const auto& name=i ? e.node->name : std::u16string(u"Root Entry");
        for (std::size_t k=0;k<name.size() && k<31;++k) put<std::uint16_t>(out,base+2*k,name[k]);
        put<std::uint16_t>(out,base+64,std::uint16_t((std::min<std::size_t>(name.size(),31)+1)*2));
        out[base+66]=i ? e.node->type : 5;
        out[base+67]=e.color;
        put<Word>(out,base+68,e.left);
        put<Word>(out,base+72,e.right);
        put<Word>(out,base+76,e.child);
        if (e.node->type!=2) {
            std::memcpy(out.data()+base+80,e.node->clsid.data(),16);
            put<Word>(out,base+96,e.node->state);
            put<std::uint64_t>(out,base+100,i ? e.node->created : 0);
            put<std::uint64_t>(out,base+108,e.node->modified);
        }
        put<Word>(out,base+116,e.start);
        put<std::uint64_t>(out,base+120,e.size);
    }
    for (std::size_t i=0;i<minifat.size();++i) put<Word>(out,at(minifat_start)+4*i,minifat[i]);
    if (!mini.empty()) std::memcpy(out.data()+at(mini_start),mini.data(),mini.size());
    for (const auto i : large) std::memcpy(out.data()+at(entries[i].start),entries[i].node->data.data(),entries[i].size);
    return out;
}

// [MS-OLEPS] property set stream, one or two sections.
struct Section {
    Guid fmtid{};
    std::map<Word,Bytes> values; // TypedPropertyValue in the section code page
    std::map<Word,std::u16string> names;
    std::uint16_t codepage{cp_unicode};
    Word locale{};
    bool has_locale{},case_sensitive{};
};
struct PropFile {
    std::uint16_t version{};
    Word os{0x0002000a};
    Guid clsid{};
    std::vector<Section> sections;
};

PropFile parse_props(const Bytes& b) {
    PropFile f;
    if (b.size()<28 || get<std::uint16_t>(b,0)!=0xfffe) throw StgError{stg_invalidheader};
    f.version=get<std::uint16_t>(b,2);
    f.os=get<Word>(b,4);
    std::memcpy(f.clsid.data(),b.data()+8,16);
    const auto count=get<Word>(b,24);
    if (count>2) throw StgError{stg_invalidheader};
    for (Word s=0;s<count;++s) {
        Section section;
        std::memcpy(section.fmtid.data(),b.data()+28+20*s,16);
        if (b.size()<28+20*s+20) throw StgError{stg_invalidheader};
        const std::size_t offset=get<Word>(b,28+20*s+16);
        const std::size_t size=get<Word>(b,offset);
        const auto n=get<Word>(b,offset+4);
        if (size>b.size()-offset || n>size/8) throw StgError{stg_invalidheader};
        std::vector<std::pair<Word,Word>> pairs;
        for (Word k=0;k<n;++k) pairs.emplace_back(get<Word>(b,offset+8+8*k),get<Word>(b,offset+12+8*k));
        std::vector<Word> starts;
        for (const auto& p : pairs) starts.push_back(p.second);
        starts.push_back(Word(size));
        std::sort(starts.begin(),starts.end());
        auto raw=[&](Word at) {
            const auto end=*std::upper_bound(starts.begin(),starts.end(),at);
            if (at>=size) throw StgError{stg_invalidheader};
            return Bytes(b.begin()+offset+at,b.begin()+offset+std::min<std::size_t>(end,size));
        };
        for (const auto& [id,at] : pairs) if (id==1) section.codepage=std::uint16_t(get<std::int16_t>(raw(at),4));
        for (const auto& [id,at] : pairs) {
            if (id==1) continue;
            const auto value=raw(at);
            if (id==0) {
                const auto entries=get<Word>(value,0);
                std::size_t p=4;
                for (Word e=0;e<entries;++e) {
                    const auto pid=get<Word>(value,p);
                    const auto length=get<Word>(value,p+4);
                    p+=8;
                    std::u16string name;
                    if (section.codepage==cp_unicode) {
                        for (Word i=0;i<length;++i) name+=char16_t(get<std::uint16_t>(value,p+2*i));
                        p+=std::size_t(length)*2;
                        p=(p+3)&~std::size_t(3);
                    } else {
                        for (Word i=0;i<length;++i) name+=char16_t(get<std::uint8_t>(value,p+i));
                        p+=length;
                    }
                    while (!name.empty() && !name.back()) name.pop_back();
                    section.names[pid]=name;
                }
            } else if (id==0x80000000u) {
                section.locale=get<Word>(value,4);
                section.has_locale=true;
            } else if (id==0x80000003u) section.case_sensitive=get<Word>(value,4)&1;
            else section.values[id]=value;
        }
        f.sections.push_back(std::move(section));
    }
    return f;
}

Bytes serialize_props(const PropFile& f) {
    Bytes out;
    append<std::uint16_t>(out,0xfffe);
    bool behaviour=false;
    for (const auto& s : f.sections) behaviour|=s.case_sensitive;
    append<std::uint16_t>(out,behaviour ? 1 : f.version);
    append<Word>(out,f.os);
    out.insert(out.end(),f.clsid.begin(),f.clsid.end());
    append<Word>(out,Word(f.sections.size()));
    const auto table=out.size();
    out.resize(table+20*f.sections.size());
    for (std::size_t s=0;s<f.sections.size();++s) {
        const auto& section=f.sections[s];
        std::memcpy(out.data()+table+20*s,section.fmtid.data(),16);
        put<Word>(out,table+20*s+16,Word(out.size()));
        std::vector<std::pair<Word,Bytes>> props;
        Bytes codepage;
        append<std::uint16_t>(codepage,2);
        append<std::uint16_t>(codepage,0);
        append<std::int16_t>(codepage,std::int16_t(section.codepage));
        pad4(codepage);
        props.emplace_back(1,codepage);
        if (!section.names.empty()) {
            Bytes d;
            append<Word>(d,Word(section.names.size()));
            for (const auto& [pid,name] : section.names) {
                append<Word>(d,pid);
                append<Word>(d,Word(name.size()+1));
                if (section.codepage==cp_unicode) {
                    for (const auto c : name) append<std::uint16_t>(d,c);
                    append<std::uint16_t>(d,0);
                    pad4(d);
                } else {
                    for (const auto c : narrow(name)) d.push_back(std::uint8_t(c));
                    d.push_back(0);
                }
            }
            pad4(d);
            props.emplace_back(0,d);
        }
        if (section.has_locale) {
            Bytes v;
            append<std::uint16_t>(v,19);
            append<std::uint16_t>(v,0);
            append<Word>(v,section.locale);
            props.emplace_back(0x80000000u,v);
        }
        if (section.case_sensitive) {
            Bytes v;
            append<std::uint16_t>(v,19);
            append<std::uint16_t>(v,0);
            append<Word>(v,1);
            props.emplace_back(0x80000003u,v);
        }
        for (const auto& [pid,value] : section.values) {
            auto padded=value;
            pad4(padded);
            props.emplace_back(pid,padded);
        }
        const auto base=out.size();
        append<Word>(out,0);
        append<Word>(out,Word(props.size()));
        const auto index=out.size();
        out.resize(index+8*props.size());
        for (std::size_t k=0;k<props.size();++k) {
            put<Word>(out,index+8*k,props[k].first);
            put<Word>(out,index+8*k+4,Word(out.size()-base));
            out.insert(out.end(),props[k].second.begin(),props[k].second.end());
        }
        put<Word>(out,base,Word(out.size()-base));
    }
    return out;
}

// https://learn.microsoft.com/windows/win32/api/coml2api/nf-coml2api-fmtidtopropstgname
constexpr char alphabet[]="abcdefghijklmnopqrstuvwxyz012345";
std::u16string fmtid_name(const Guid& id) {
    if (id==fmtid_summary) return u"\005SummaryInformation";
    if (id==fmtid_docsummary || id==fmtid_user) return u"\005DocumentSummaryInformation";
    std::u16string name=u"\005";
    unsigned bit=0;
    for (unsigned i=0;i<26;++i) {
        unsigned value=0;
        const bool byte_start=bit%8==0;
        for (unsigned k=0;k<5;++k,++bit) if (bit<128 && (id[bit/8]>>(bit%8))&1) value|=1u<<k;
        // Windows capitalises letters that begin at a byte boundary.
        auto ch=char16_t(alphabet[value]);
        if (byte_start && ch>=u'a' && ch<=u'z') ch=char16_t(ch-32);
        name+=ch;
    }
    return name;
}
std::optional<Guid> name_fmtid(std::u16string_view name) {
    if (fold(name)==fold(u"\005SummaryInformation")) return fmtid_summary;
    if (fold(name)==fold(u"\005DocumentSummaryInformation")) return fmtid_docsummary;
    if (name.size()!=27 || name[0]!=5) return std::nullopt;
    Guid id{};
    unsigned bit=0;
    for (unsigned i=1;i<27;++i) {
        auto c=name[i];
        if (c>=u'A' && c<=u'Z') c=char16_t(c+32);
        const auto* found=std::strchr(alphabet,int(c));
        if (!c || !found) return std::nullopt;
        const unsigned value=unsigned(found-alphabet);
        for (unsigned k=0;k<5;++k,++bit) if (bit<128 && (value>>k)&1) id[bit/8]|=std::uint8_t(1u<<(bit%8));
    }
    return id;
}

unsigned element_width(std::uint16_t vt) {
    switch (vt) {
    case 16: case 17: return 1;
    case 2: case 11: case 18: return 2;
    case 3: case 4: case 10: case 19: case 22: case 23: return 4;
    case 5: case 6: case 7: case 20: case 21: case 64: case 8: case 30: case 31: return 8;
    case 72: return 16;
    case 12: return 24;
    default: return 0;
    }
}

enum class Kind { storage, propset, writer, stream, enum_stat, lockbytes, propstg, prop_enum, set_enum };
struct KindInfo { Kind kind; char letter; unsigned slots; };
constexpr KindInfo kinds[]{
    {Kind::storage,'S',18},{Kind::propset,'P',7},{Kind::writer,'W',6},{Kind::stream,'T',14},{Kind::enum_stat,'E',7},
    {Kind::lockbytes,'L',10},{Kind::propstg,'Q',15},{Kind::prop_enum,'R',7},{Kind::set_enum,'N',7},
};
constexpr std::string_view prefix="COM.Stg.";

struct HLock { Va handle{}; bool owner{}; std::uint64_t size{}; };

struct Object;
struct Doc {
    std::shared_ptr<Node> root,snapshot;
    std::shared_ptr<File> file;
    Va lockbytes{};                    // guest ILockBytes holding a reference
    std::shared_ptr<Object> ours;      // our HGLOBAL ILockBytes, when that is the backing
    std::u16string path;
    Word mode{};
    bool transacted{},dirty{},remove{};
    unsigned objects{};
    // Only overlapping opens can observe a change of file generation.
    std::shared_ptr<std::uint64_t> current;
    std::uint64_t generation{};
};

struct StatEntry {
    std::u16string name;
    Word type{};
    std::uint64_t size{},mtime{},ctime{},atime{};
    Guid clsid{};
    Word state{};
};
struct PropEntry { std::u16string name; bool named{}; Word id{}; std::uint16_t vt{}; };
struct SetEntry { Guid fmtid{},clsid{}; Word flags{}; std::uint64_t mtime{},ctime{}; };

struct PropSet {
    std::shared_ptr<Node> parent,stream;
    std::shared_ptr<Node> element;
    Guid fmtid{};
    Word flags{},mode{};
    Guid clsid{};
    Section section;
    bool dirty{};
};

struct Object {
    Kind kind{};
    Va self{};
    Word refs{1};
    std::shared_ptr<Doc> doc;
    std::shared_ptr<Node> node;
    Word mode{};
    bool root{},opened{},reverted{},begun{},created{},writer{};
    std::u16string last; // IEnumSTATSTG position, live in element order
    std::uint64_t position{};
    std::vector<PropEntry> props;
    std::vector<SetEntry> sets;
    std::size_t cursor{};
    std::shared_ptr<HLock> hlock;
    std::shared_ptr<PropSet> set;
    std::shared_ptr<Node> snapshot; // last commit of a transacted child storage
};

struct Scratch {
    VirtualMemory& vm;
    Va address;
    Scratch(VirtualMemory& vm,std::size_t bytes) : vm(vm),address(vm.allocate(std::max<std::size_t>(bytes,8),true)) {
        if (!address) throw std::bad_alloc();
    }
    ~Scratch() { vm.release(address); }
};

Word stg_from_file(Word error) {
    switch (error) {
    case 2: case 3: case 5: case 6: case 8: case 19: case 29: case 30: case 32: case 33: case 80: case 112:
        return 0x80030000u|error;
    case 183: return stg_filealreadyexists;
    case 123: case 161: return stg_invalidname;
    default: return 0x80070000u|(error&0xffff);
    }
}

std::optional<std::u16string> element_name(Memory& m,Va address) {
    std::u16string name;
    for (unsigned i=0;i<32;++i) {
        const auto c=m.read<char16_t>(address+2*i);
        if (!c) return name;
        name+=c;
    }
    return std::nullopt;
}
bool valid_element(std::u16string_view name) {
    if (name.empty() || name.size()>31) return false;
    return name.find_first_of(u"\\/:!")==std::u16string_view::npos;
}
} // namespace

struct Com::Storages {
    Com& owner;
    VirtualMemory& vm;
    std::recursive_mutex mutex;
    std::map<char,std::vector<Va>> services;
    std::map<char,Va> tables;
    std::map<Va,std::shared_ptr<Object>> objects;

    explicit Storages(Com& com) : owner(com),vm(com.vm_) {}

    static const KindInfo& info(Kind kind) {
        for (const auto& k : kinds) if (k.kind==kind) return k;
        return kinds[0];
    }

    Va task(Memory& m,std::size_t bytes) {
        std::lock_guard lock(owner.native_mutex_);
        return owner.heap(m,"HeapAlloc",bytes);
    }
    void task_free(Memory& m,Va address) {
        std::lock_guard lock(owner.native_mutex_);
        owner.heap(m,"HeapFree",address);
    }
    Va task_wide(Memory& m,std::u16string_view text) {
        const auto p=task(m,(text.size()+1)*2);
        if (!p) throw std::bad_alloc();
        m.write(p,text.data(),text.size()*2);
        m.write<char16_t>(p+text.size()*2,0);
        return p;
    }
    Va global(Memory& m,std::string_view name,Va a=0,Va b=0,Va c=0) {
        const std::array args{a,b,c};
        Call nested(m,args);
        return vm.dispatch(name,nested).value_or(0);
    }

    Va table(Memory& m,Kind kind) {
        const auto& k=info(kind);
        auto& address=tables[k.letter];
        if (!address) {
            address=vm.allocate(k.slots*8);
            if (!address) throw std::bad_alloc();
            const auto& slots=services.at(k.letter);
            m.write(address,slots.data(),slots.size()*8);
        }
        return address;
    }

    Va make(Memory& m,const std::shared_ptr<Object>& o) {
        const bool dual=o->kind==Kind::storage;
        o->self=vm.allocate(dual ? 24 : 8,true);
        if (!o->self) throw std::bad_alloc();
        m.write(o->self,table(m,o->kind));
        if (dual) {
            m.write(o->self+8,table(m,Kind::propset));
            m.write(o->self+16,table(m,Kind::writer));
            objects[o->self+8]=o;
            objects[o->self+16]=o;
        }
        objects[o->self]=o;
        if (o->doc) ++o->doc->objects;
        if (o->opened) ++o->node->opens;
        return o->self;
    }

    std::shared_ptr<Object> ours(Va pointer,Kind kind) {
        const auto it=objects.find(pointer);
        if (it==objects.end() || it->second->kind!=kind) return {};
        if (kind==Kind::storage && pointer!=it->second->self) return {};
        return it->second;
    }

    static std::shared_ptr<Node> node_of(const Object& o) { return o.root ? o.doc->root : o.node; }

    Va vcall(Call& c,Va self,unsigned slot,std::initializer_list<Va> args) {
        const auto table=c.memory.read<Va>(self);
        const auto target=c.memory.read<Va>(table+8*slot);
        if (!target) throw StgError{e_pointer};
        std::vector<Va> values{self};
        values.insert(values.end(),args);
        return c.callback(target,values);
    }

    // Backing store access.
    Bytes hglobal_read(Memory& m,HLock& lock,std::uint64_t offset,std::uint64_t count) {
        Bytes out;
        if (offset>=lock.size) return out;
        out.resize(std::min(count,lock.size-offset));
        if (out.empty()) return out;
        const auto p=global(m,"GlobalLock",lock.handle);
        if (!p) throw StgError{stg_insufficientmemory};
        try { m.read(p+offset,out.data(),out.size()); }
        catch (...) { global(m,"GlobalUnlock",lock.handle); throw; }
        global(m,"GlobalUnlock",lock.handle);
        return out;
    }
    Word hglobal_resize(Memory& m,HLock& lock,std::uint64_t size) {
        if (size>0x7fffffffu) return stg_mediumfull;
        if (size>global(m,"GlobalSize",lock.handle) && global(m,"GlobalReAlloc",lock.handle,size,0x42)!=lock.handle)
            return stg_mediumfull;
        if (size>lock.size) {
            // Zero the newly exposed range of a shrunk-then-grown block.
            const auto p=global(m,"GlobalLock",lock.handle);
            if (p) {
                const Bytes zero(size-lock.size);
                m.write(p+lock.size,zero.data(),zero.size());
                global(m,"GlobalUnlock",lock.handle);
            }
        }
        lock.size=size;
        return 0;
    }
    Word hglobal_write(Memory& m,HLock& lock,std::uint64_t offset,const std::uint8_t* data,std::size_t count) {
        if (!count) return 0;
        if (offset+count>lock.size) {
            if (const auto hr=hglobal_resize(m,lock,offset+count)) return hr;
        }
        const auto p=global(m,"GlobalLock",lock.handle);
        if (!p) return stg_insufficientmemory;
        try { m.write(p+offset,data,count); }
        catch (...) { global(m,"GlobalUnlock",lock.handle); throw; }
        global(m,"GlobalUnlock",lock.handle);
        return 0;
    }

    Bytes load(Call& c,Doc& d) {
        auto& m=c.memory;
        if (d.file) {
            Bytes out(d.file->size());
            std::size_t done=0;
            while (done<out.size()) {
                const auto n=d.file->read_at(out.data()+done,out.size()-done,done);
                if (!n) break;
                done+=n;
            }
            out.resize(done);
            return out;
        }
        if (d.ours) return hglobal_read(m,*d.ours->hlock,0,d.ours->hlock->size);
        if (d.lockbytes) {
            Scratch stat(vm,80);
            if (const auto hr=Word(vcall(c,d.lockbytes,9,{stat.address,1})); hr>>31) throw StgError{hr};
            const auto size=m.read<std::uint64_t>(stat.address+16);
            if (size>0x7fffffffu) throw StgError{stg_insufficientmemory};
            Bytes out(size);
            if (!size) return out;
            Scratch buffer(vm,size+8);
            if (const auto hr=Word(vcall(c,d.lockbytes,3,{0,buffer.address+8,size,buffer.address})); hr>>31) throw StgError{hr};
            out.resize(std::min<std::size_t>(size,m.read<Word>(buffer.address)));
            m.read(buffer.address+8,out.data(),out.size());
            return out;
        }
        return {};
    }

    void store(Call& c,Doc& d,const Bytes& bytes) {
        auto& m=c.memory;
        if (d.file) {
            std::size_t done=0;
            while (done<bytes.size()) {
                const auto n=d.file->write_at(bytes.data()+done,bytes.size()-done,done);
                if (!n) throw StgError{0x8003001d};
                done+=n;
            }
            d.file->set_size(std::int64_t(bytes.size()));
            return;
        }
        if (d.ours) {
            auto& lock=*d.ours->hlock;
            if (const auto hr=hglobal_write(m,lock,0,bytes.data(),bytes.size())) throw StgError{hr};
            if (lock.size!=bytes.size()) hglobal_resize(m,lock,bytes.size());
            return;
        }
        if (d.lockbytes) {
            Scratch buffer(vm,bytes.size()+8);
            m.write(buffer.address+8,bytes.data(),bytes.size());
            if (const auto hr=Word(vcall(c,d.lockbytes,4,{0,buffer.address+8,bytes.size(),buffer.address})); hr>>31) throw StgError{hr};
            if (m.read<Word>(buffer.address)!=bytes.size()) throw StgError{0x8003001d}; // STG_E_WRITEFAULT
            if (const auto hr=Word(vcall(c,d.lockbytes,6,{bytes.size()})); hr>>31) throw StgError{hr};
            if (const auto hr=Word(vcall(c,d.lockbytes,5,{})); hr>>31) throw StgError{hr};
        }
    }

    void flush(Call& c,Doc& d) {
        if (!d.file && !d.ours && !d.lockbytes) { d.dirty=false; return; }
        store(c,d,write_cfb(*d.root));
        d.dirty=false;
        if (d.current) d.generation=++*d.current;
    }
    void flush_direct(Call& c,Doc& d) {
        if (!d.transacted && d.dirty) flush(c,d);
    }

    void finalize(Call& c,Doc& d) {
        try { flush_direct(c,d); } catch (...) { /* Nothing is left to report a release failure to. */ }
        d.file.reset();
        if (d.ours) {
            auto lock=d.ours;
            d.ours.reset();
            release(c,lock);
        } else if (d.lockbytes) {
            const auto lockbytes=d.lockbytes;
            d.lockbytes=0;
            try { vcall(c,lockbytes,2,{}); } catch (const StgError&) {}
        }
        if (d.remove && owner.files_) {
            try { owner.files_->remove(d.path); } catch (const FileError&) {}
        }
    }

    Word release(Call& c,const std::shared_ptr<Object>& o) {
        if (!o->refs) return 0;
        const auto left=--o->refs;
        if (left) return left;
        objects.erase(o->self);
        if (o->kind==Kind::storage) {
            objects.erase(o->self+8);
            objects.erase(o->self+16);
        }
        vm.release(o->self);
        if (o->kind==Kind::storage && !o->reverted) {
            revert_children(*o);
            if (o->snapshot) restore(*o->node,*o->snapshot); // uncommitted changes are discarded
        }
        if (o->kind==Kind::propstg && o->set && o->set->dirty) {
            try { commit_props(*o); } catch (...) {}
        }
        if (o->opened && o->node && o->node->opens) --o->node->opens;
        // A simple-mode stream occupies at least one 4096-byte allocation.
        if (o->kind==Kind::stream && o->doc && (o->doc->mode&stgm_simple) && o->node->data.size()<mini_cutoff)
            o->node->data.resize(mini_cutoff);
        if (o->kind==Kind::lockbytes && o->hlock && o->hlock->owner) global(c.memory,"GlobalFree",o->hlock->handle);
        // Every object, reverted or not, pins the backing file or lockbytes
        // until its own release.
        if (o->doc) {
            if (!o->reverted && (o->kind==Kind::stream || o->kind==Kind::storage || o->kind==Kind::propstg)) {
                try { flush_direct(c,*o->doc); } catch (...) {}
            }
            if (!--o->doc->objects) finalize(c,*o->doc);
        }
        return 0;
    }

    // Releasing a storage reverts every element opened beneath it. Buffered
    // property sets are committed first, as their own release would.
    void revert_children(Object& parent) {
        const auto top=node_of(parent);
        std::set<const Node*> subtree;
        std::function<void(const Node&)> collect=[&](const Node& n) {
            subtree.insert(&n);
            for (const auto& child : n.children) collect(*child);
        };
        collect(*top);
        std::vector<std::shared_ptr<Object>> victims;
        for (const auto& [address,o] : objects) {
            if (address!=o->self || o.get()==&parent || o->doc!=parent.doc || o->reverted || !o->node) continue;
            if (o->kind==Kind::enum_stat) continue; // enumerators keep their own snapshot of the tree
            if (parent.root || subtree.contains(o->node.get())) victims.push_back(o);
        }
        for (const auto& o : victims) {
            if (o->kind==Kind::propstg && o->set && o->set->dirty) {
                try { commit_props(*o); } catch (...) {}
            }
            o->reverted=true;
            if (o->opened && o->node->opens) --o->node->opens;
            o->opened=false;
        }
    }

    Word query(Call& c,const std::shared_ptr<Object>& o,Kind iface) {
        auto& m=c.memory;
        const auto riid=c.arg(1), out=c.arg(2);
        if (!out) return e_pointer;
        m.write<Va>(out,0);
        if (!riid) return e_invalidarg;
        const auto id=m.read<Guid>(riid);
        Va result{};
        switch (o->kind) {
        case Kind::storage:
            if (id==iid_unknown || id==iid_storage) result=o->self;
            else if (id==iid_propset) result=o->self+8;
            else if (id==iid_writerlock && o->root && (o->doc->mode&0x400000) && writable(o->mode)) result=o->self+16;
            break;
        case Kind::stream: if (id==iid_unknown || id==iid_stream || id==iid_sequential) result=o->self; break;
        case Kind::enum_stat: if (id==iid_unknown || id==iid_enumstatstg) result=o->self; break;
        case Kind::lockbytes: if (id==iid_unknown || id==iid_lockbytes) result=o->self; break;
        case Kind::propstg: if (id==iid_unknown || id==iid_propstg) result=o->self; break;
        case Kind::prop_enum: if (id==iid_unknown || id==iid_enumprop) result=o->self; break;
        case Kind::set_enum: if (id==iid_unknown || id==iid_enumset) result=o->self; break;
        default: break;
        }
        (void)iface;
        if (!result) return e_nointerface;
        ++o->refs;
        m.write(out,result);
        return 0;
    }

    // STATSTG on Win64: name, type, cbSize, mtime, ctime, atime, grfMode,
    // grfLocksSupported, clsid, grfStateBits, reserved.
    Word write_stat(Memory& m,Va out,const StatEntry& s,Word mode,Word flag) {
        m.check_write(out,80);
        Bytes raw(80);
        put<Word>(raw,8,s.type);
        put<std::uint64_t>(raw,16,s.size);
        put<std::uint64_t>(raw,24,s.mtime);
        put<std::uint64_t>(raw,32,s.ctime);
        put<std::uint64_t>(raw,40,s.atime);
        put<Word>(raw,48,mode);
        std::memcpy(raw.data()+56,s.clsid.data(),16);
        put<Word>(raw,72,s.state);
        if (!(flag&1) && !s.name.empty()) put<Va>(raw,0,task_wide(m,s.name));
        m.write(out,raw.data(),raw.size());
        return 0;
    }
    static StatEntry entry(const Node& n) {
        StatEntry s;
        s.name=n.name;
        s.type=n.type==2 ? 2 : 1;
        if (n.type==2) s.size=n.data.size();
        else {
            s.mtime=n.modified;
            s.ctime=n.created;
            s.clsid=n.clsid;
            s.state=n.state;
        }
        return s;
    }

    static Word check_child_mode(Word mode,bool stream) {
        if ((mode&~stgm_known) || (mode&stgm_access)==3) return stg_invalidflag;
        if ((mode&stgm_share)!=stgm_exclusive) return stg_invalidflag;
        if (mode&stgm_deleteonrelease) return stg_invalidfunction;
        if (mode&(stgm_convert|stgm_priority)) return stg_invalidflag;
        if (stream && (mode&stgm_transacted)) return stg_invalidfunction;
        return 0;
    }
    static bool writable(Word mode) { return (mode&stgm_access)!=0; }

    void touch(Doc& d,Node& n) {
        if (n.type!=2) n.modified=filetime_now();
        d.dirty=true;
    }

    Word open_child(Call& c,const std::shared_ptr<Object>& o,const std::shared_ptr<Node>& node,Kind kind,Word mode,Va out) {
        auto child=std::make_shared<Object>();
        child->kind=kind;
        child->doc=o->doc;
        child->node=node;
        child->mode=mode;
        child->opened=true;
        if (kind==Kind::storage && (mode&stgm_transacted)) child->snapshot=clone_tree(*node);
        c.memory.write(out,make(c.memory,child));
        return 0;
    }

    void copy_into(Doc& d,const Node& source,Node& target,const std::set<std::u16string>& exclude,bool streams,bool storages) {
        for (const auto& child : source.children) {
            if (exclude.contains(fold(child->name))) continue;
            if (child->type==2 ? !streams : !storages) continue;
            auto existing=target.find(child->name);
            if (child->type!=2 && existing && existing->type!=2) {
                existing->clsid=child->clsid;
                existing->state=child->state;
                copy_into(d,*child,*existing,{},streams,storages);
                continue;
            }
            if (existing) detach(target,existing);
            if (child->type==2 || streams) target.children.push_back(clone_tree(*child));
            else {
                // Excluding IStream applies at every level of the copy.
                auto copy=std::make_shared<Node>(*child);
                copy->children.clear();
                copy->opens=0;
                copy_into(d,*child,*copy,{},streams,storages);
                target.children.push_back(copy);
            }
        }
        target.modified=filetime_now();
        d.dirty=true;
    }

    // Copy an element tree into an application IStorage through its vtable.
    Word copy_foreign(Call& c,const Node& source,Va target) {
        auto& m=c.memory;
        Scratch out(vm,8);
        for (const auto& child : source.children) {
            m.write<Va>(out.address,0);
            const auto name=task_wide(m,child->name);
            Word hr;
            if (child->type==2) {
                hr=Word(vcall(c,target,3,{name,0x1012,0,0,out.address}));
                if (!(hr>>31)) {
                    const auto stream=m.read<Va>(out.address);
                    if (!child->data.empty()) {
                        Scratch buffer(vm,child->data.size()+8);
                        m.write(buffer.address+8,child->data.data(),child->data.size());
                        hr=Word(vcall(c,stream,4,{buffer.address+8,child->data.size(),buffer.address}));
                    }
                    vcall(c,stream,2,{});
                }
            } else {
                hr=Word(vcall(c,target,5,{name,0x1012,0,0,out.address}));
                if (!(hr>>31)) {
                    const auto storage=m.read<Va>(out.address);
                    Scratch id(vm,16);
                    m.write(id.address,child->clsid);
                    vcall(c,storage,15,{id.address});
                    vcall(c,storage,16,{child->state,0xffffffffu});
                    hr=copy_foreign(c,*child,storage);
                    vcall(c,storage,2,{});
                }
            }
            task_free(m,name);
            if (hr>>31) return hr;
        }
        return 0;
    }

    Word storage_method(Call& c,const std::shared_ptr<Object>& o,unsigned slot) {
        auto& m=c.memory;
        auto& d=*o->doc;
        const auto node=node_of(*o);
        if (node->removed) return stg_reverted;
        switch (slot) {
        case 3: case 5: { // CreateStream, CreateStorage
            const bool stream=slot==3;
            const auto out=c.arg(5);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (!c.arg(1)) return stg_invalidname;
            const auto name=element_name(m,c.arg(1));
            if (!name || !valid_element(*name)) return stg_invalidname;
            const auto mode=Word(c.arg(2));
            if (const auto hr=check_child_mode(mode,stream)) return hr;
            if (Word(c.arg(3)) || Word(c.arg(4))) return stg_invalidparameter;
            if (d.mode&stgm_simple) {
                // Simple mode has one level of streams, created once.
                if (!stream) return stg_invalidfunction;
                if (mode&stgm_create) return stg_invalidflag;
            }
            if (!writable(o->mode) && !(o->mode&stgm_transacted)) return stg_accessdenied;
            if (auto existing=node->find(*name)) {
                if (!(mode&stgm_create)) return stg_filealreadyexists;
                detach(*node,existing); // open objects on the old element are reverted
            }
            auto child=std::make_shared<Node>();
            child->name=*name;
            child->type=stream ? 2 : 1;
            if (!stream) child->created=child->modified=filetime_now();
            node->children.push_back(child);
            touch(d,*node);
            if (const auto hr=open_child(c,o,child,stream ? Kind::stream : Kind::storage,mode&~stgm_create,out)) return hr;
            objects.at(m.read<Va>(out))->created=true;
            return s_ok;
        }
        case 4: case 6: { // OpenStream, OpenStorage
            const bool stream=slot==4;
            const auto out=c.arg(stream ? 5 : 6);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (!c.arg(1)) return stg_invalidpointer;
            const auto name=element_name(m,c.arg(1));
            if (!name || !valid_element(*name)) return stg_invalidname;
            const auto mode=Word(c.arg(3));
            if (!stream && (d.mode&stgm_simple)) return stg_invalidfunction;
            if (const auto hr=check_child_mode(mode,stream)) return hr;
            if (mode&stgm_create) return stg_invalidflag;
            if (stream ? (c.arg(2) || Word(c.arg(4))) : Word(c.arg(5))) return stg_invalidparameter;
            // Children of a transacted root write into its transaction.
            if (writable(mode) && !writable(o->mode) && !d.transacted) return stg_invalidflag;
            const auto child=node->find(*name);
            if (!child || (child->type==2)!=stream) return stg_filenotfound;
            if (child->opens) return stg_accessdenied;
            return open_child(c,o,child,stream ? Kind::stream : Kind::storage,mode,out);
        }
        case 7: { // CopyTo
            const Word count=Word(c.arg(1)); const Va iids=c.arg(2), snb=c.arg(3), target=c.arg(4);
            if (!target) return stg_invalidpointer;
            if (count && !iids) return stg_invalidparameter;
            bool streams=true,storages=true;
            for (Word i=0;i<count;++i) {
                const auto id=m.read<Guid>(iids+16*i);
                if (id==iid_stream) streams=false;
                if (id==iid_storage) storages=false;
            }
            std::set<std::u16string> exclude;
            for (Va at=snb;at;at+=8) {
                const auto entry=m.read<Va>(at);
                if (!entry) break;
                exclude.insert(fold(c.wide(entry)));
            }
            if (const auto dest=ours(target,Kind::storage)) {
                const auto to=node_of(*dest);
                if (to->removed) return stg_reverted;
                if (!writable(dest->mode)) return stg_accessdenied;
                if (to==node) return s_ok;
                std::function<bool(const Node&)> contains=[&](const Node& n) {
                    for (const auto& child : n.children) if (child==to || contains(*child)) return true;
                    return false;
                };
                // Copy from a snapshot so a destination inside the source
                // receives the tree as it was before the copy.
                if (storages && contains(*node)) return stg_accessdenied;
                const auto source=clone_tree(*node);
                to->clsid=node->clsid;
                copy_into(*dest->doc,*source,*to,exclude,streams,storages);
                return s_ok;
            }
            Node filtered;
            for (const auto& child : node->children)
                if (!exclude.contains(fold(child->name)) && (child->type==2 ? streams : storages)) filtered.children.push_back(child);
            Scratch id(vm,16);
            m.write(id.address,node->clsid);
            vcall(c,target,15,{id.address});
            return copy_foreign(c,filtered,target);
        }
        case 8: { // MoveElementTo
            const auto flags=Word(c.arg(4));
            if (flags>1) return stg_invalidflag;
            if (!c.arg(1) || !c.arg(3)) return stg_invalidpointer;
            const auto name=element_name(m,c.arg(1));
            const auto renamed=element_name(m,c.arg(3));
            if (!name || !renamed || !valid_element(*renamed)) return stg_invalidname;
            const auto dest=ours(c.arg(2),Kind::storage);
            if (!dest) return stg_invalidparameter;
            const auto child=node->find(*name);
            if (!child) return stg_filenotfound;
            if (child->opens) return stg_accessdenied;
            if (!writable(dest->mode) || (!flags && !writable(o->mode))) return stg_accessdenied;
            const auto to=node_of(*dest);
            if (to->removed) return stg_reverted;
            if (auto existing=to->find(*renamed)) {
                if (existing==child) return s_ok;
                if (existing->opens) return stg_accessdenied;
                detach(*to,existing);
            }
            auto copy=clone_tree(*child);
            copy->name=*renamed;
            to->children.push_back(copy);
            touch(*dest->doc,*to);
            if (!flags) {
                detach(*node,child);
                touch(d,*node);
            }
            return s_ok;
        }
        case 9: // Commit
            if (!writable(o->mode)) return stg_accessdenied;
            if (o->snapshot) o->snapshot=clone_tree(*node);
            if (o->root && d.transacted) {
                // STGC_ONLYIFCURRENT fails once another opener has committed.
                if ((Word(c.arg(1))&2) && d.current && *d.current!=d.generation) return 0x80030103;
                d.snapshot=clone_tree(*d.root);
                flush(c,d);
            } else flush_direct(c,d);
            return s_ok;
        case 10: // Revert
            if (o->snapshot) {
                restore(*node,*o->snapshot);
                return s_ok;
            }
            if (o->root && d.transacted && d.snapshot) {
                for (const auto& child : d.root->children) mark_removed(*child);
                d.root=clone_tree(*d.snapshot);
                d.dirty=false;
            }
            return s_ok;
        case 11: { // EnumElements
            const auto out=c.arg(4);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (Word(c.arg(1)) || c.arg(2) || Word(c.arg(3))) return stg_invalidparameter;
            auto e=std::make_shared<Object>();
            e->kind=Kind::enum_stat;
            e->doc=o->doc;
            e->node=node;
            e->opened=true; // an enumerator keeps its storage open
            m.write(out,make(m,e));
            return s_ok;
        }
        case 12: case 13: { // DestroyElement, RenameElement
            if (!c.arg(1) || (slot==13 && !c.arg(2))) return stg_invalidpointer;
            const auto name=element_name(m,c.arg(1));
            if (!name) return stg_invalidname;
            if (!writable(o->mode)) return stg_accessdenied;
            const auto child=node->find(*name);
            if (slot==12) {
                if (!child) return stg_filenotfound;
                detach(*node,child);
                touch(d,*node);
                return s_ok;
            }
            const auto renamed=element_name(m,c.arg(2));
            if (!renamed || !valid_element(*renamed)) return stg_invalidname;
            if (!child) return stg_filenotfound;
            if (const auto existing=node->find(*renamed); existing && existing!=child) return stg_accessdenied;
            if (child->opens) return stg_accessdenied;
            child->name=*renamed;
            touch(d,*node);
            return s_ok;
        }
        case 14: { // SetElementTimes
            std::shared_ptr<Node> target=node;
            if (c.arg(1)) {
                const auto name=element_name(m,c.arg(1));
                if (!name) return stg_invalidname;
                target=node->find(*name);
                if (!target) return stg_filenotfound;
            }
            if (!writable(o->mode)) return stg_accessdenied;
            if (target->type!=2) {
                if (c.arg(2)) target->created=m.read<std::uint64_t>(c.arg(2));
                if (c.arg(4)) target->modified=m.read<std::uint64_t>(c.arg(4));
                d.dirty=true;
            }
            return s_ok;
        }
        case 15: // SetClass
            if (!c.arg(1)) return stg_invalidpointer;
            if (!writable(o->mode)) return stg_accessdenied;
            node->clsid=m.read<Guid>(c.arg(1));
            d.dirty=true;
            return s_ok;
        case 16: // SetStateBits
            if (!writable(o->mode)) return stg_accessdenied;
            node->state=(node->state&~Word(c.arg(2)))|(Word(c.arg(1))&Word(c.arg(2)));
            d.dirty=true;
            return s_ok;
        case 17: { // Stat
            if (!c.arg(1)) return stg_invalidpointer;
            const auto flag=Word(c.arg(2));
            if (flag>2) return stg_invalidflag;
            auto s=entry(*node);
            s.type=1;
            if (o->root) s.name=d.path;
            return write_stat(m,c.arg(1),s,o->mode,flag);
        }
        default: return e_notimpl;
        }
    }

    Word stream_method(Call& c,const std::shared_ptr<Object>& o,unsigned slot) {
        auto& m=c.memory;
        const auto node=o->node;
        if (node->removed) return stg_reverted;
        auto& data=node->data;
        switch (slot) {
        case 3: { // Read
            const auto buffer=c.arg(1), counter=c.arg(3);
            const auto count=Word(c.arg(2));
            if (counter) m.write<Word>(counter,0);
            if (!buffer) return stg_invalidpointer;
            if ((o->mode&stgm_access)==1) return stg_accessdenied;
            const auto n=o->position<data.size() ? std::min<std::uint64_t>(count,data.size()-o->position) : 0;
            if (n) m.write(buffer,data.data()+o->position,n);
            o->position+=n;
            if (counter) m.write(counter,Word(n));
            return s_ok;
        }
        case 4: { // Write
            const auto buffer=c.arg(1), counter=c.arg(3);
            const auto count=Word(c.arg(2));
            if (counter) m.write<Word>(counter,0);
            if (!buffer) return stg_invalidpointer;
            if (!writable(o->mode)) return stg_accessdenied;
            if (!count) return s_ok;
            if (o->position+count>0x7fffffffu) return stg_mediumfull;
            Bytes bytes(count);
            m.read(buffer,bytes.data(),count);
            if (o->position+count>data.size()) data.resize(o->position+count);
            std::copy(bytes.begin(),bytes.end(),data.begin()+o->position);
            o->position+=count;
            o->doc->dirty=true;
            if (counter) m.write(counter,count);
            return s_ok;
        }
        case 5: { // Seek
            const auto distance=c.arg(1);
            const auto origin=Word(c.arg(2));
            if (origin>2) return stg_invalidfunction;
            const std::int64_t base=origin==0 ? 0 : origin==1 ? std::int64_t(o->position) : std::int64_t(data.size());
            const auto next=base+std::int64_t(distance);
            if (next<0) return stg_invalidfunction;
            o->position=std::uint64_t(next);
            if (c.arg(3)) m.write<std::uint64_t>(c.arg(3),o->position);
            return s_ok;
        }
        case 6: { // SetSize
            if (!writable(o->mode)) return stg_accessdenied;
            const auto size=c.arg(1);
            if (size>0x7fffffffu) return stg_mediumfull;
            if (size!=data.size()) {
                data.resize(size);
                if (data.capacity()>65536 && size<data.capacity()/4) data.shrink_to_fit();
                o->doc->dirty=true;
            }
            return s_ok;
        }
        case 7: { // CopyTo
            const auto target=c.arg(1), requested=c.arg(2), reads=c.arg(3), writes=c.arg(4);
            if (reads) m.write<std::uint64_t>(reads,0);
            if (writes) m.write<std::uint64_t>(writes,0);
            if (!target) return stg_invalidpointer;
            if ((o->mode&stgm_access)==1) return stg_accessdenied;
            const auto n=o->position<data.size() ? std::min<std::uint64_t>(requested,data.size()-o->position) : 0;
            const Bytes chunk(data.begin()+o->position,data.begin()+o->position+n);
            o->position+=n;
            if (reads) m.write<std::uint64_t>(reads,n);
            if (!n) return s_ok;
            if (const auto dest=ours(target,Kind::stream)) {
                if (dest->node->removed) return stg_reverted;
                if (!writable(dest->mode)) return stg_accessdenied;
                auto& to=dest->node->data;
                if (dest->position+n>to.size()) to.resize(dest->position+n);
                std::copy(chunk.begin(),chunk.end(),to.begin()+dest->position);
                dest->position+=n;
                dest->doc->dirty=true;
                if (writes) m.write<std::uint64_t>(writes,n);
                return s_ok;
            }
            Scratch buffer(vm,n+8);
            m.write(buffer.address+8,chunk.data(),n);
            const auto hr=Word(vcall(c,target,4,{buffer.address+8,n,buffer.address}));
            if (writes) m.write<std::uint64_t>(writes,m.read<Word>(buffer.address));
            return hr;
        }
        case 8: flush_direct(c,*o->doc); return s_ok;
        case 9: return s_ok;
        case 10: case 11: return stg_invalidfunction;
        case 12: { // Stat
            if (!c.arg(1)) return stg_invalidpointer;
            const auto flag=Word(c.arg(2));
            if (flag>2) return stg_invalidflag;
            auto stat=entry(*node);
            if (o->created && (o->doc->mode&stgm_simple)) stat.size=o->position;
            return write_stat(m,c.arg(1),stat,o->mode,flag);
        }
        case 13: { // Clone
            if (!c.arg(1)) return stg_invalidpointer;
            m.write<Va>(c.arg(1),0);
            auto copy=std::make_shared<Object>();
            copy->kind=Kind::stream;
            copy->doc=o->doc;
            copy->node=node;
            copy->mode=o->mode;
            copy->position=o->position;
            m.write(c.arg(1),make(m,copy));
            return s_ok;
        }
        default: return e_notimpl;
        }
    }

    template<class Entries,class Writer>
    Word enum_method(Call& c,const std::shared_ptr<Object>& o,unsigned slot,Entries& list,std::size_t size,Writer write) {
        auto& m=c.memory;
        switch (slot) {
        case 3: { // Next
            const Word count=Word(c.arg(1)); const Va out=c.arg(2), fetched=c.arg(3);
            if (!out) return stg_invalidpointer;
            if (count>1 && !fetched) return stg_invalidparameter;
            Word n=0;
            for (;n<count && o->cursor<list.size();++n,++o->cursor) write(m,out+size*n,list[o->cursor]);
            if (fetched) m.write(fetched,n);
            return n==count ? s_ok : s_false;
        }
        case 4: { // Skip
            const auto count=Word(c.arg(1));
            const auto left=list.size()-o->cursor;
            o->cursor+=std::min<std::size_t>(count,left);
            return count<=left ? s_ok : s_false;
        }
        case 5: o->cursor=0; return s_ok;
        case 6: { // Clone
            if (!c.arg(1)) return stg_invalidpointer;
            auto copy=std::make_shared<Object>(*o);
            copy->refs=1;
            copy->doc.reset();
            copy->opened=false;
            m.write(c.arg(1),make(m,copy));
            return s_ok;
        }
        default: return e_notimpl;
        }
    }

    // IEnumSTATSTG follows the live element tree: elements destroyed or
    // added after creation are seen in order after the current position.
    Word stat_enum(Call& c,const std::shared_ptr<Object>& o,unsigned slot) {
        auto& m=c.memory;
        if (o->node->removed) return stg_reverted;
        auto remaining=[&] {
            auto kids=o->node->children;
            std::sort(kids.begin(),kids.end(),[](const auto& a,const auto& b) { return cfb_less(a->name,b->name); });
            std::vector<std::shared_ptr<Node>> out;
            for (const auto& kid : kids) if (!o->begun || cfb_less(o->last,kid->name)) out.push_back(kid);
            return out;
        };
        switch (slot) {
        case 3: case 4: {
            const auto count=Word(c.arg(1));
            const auto out=c.arg(2), fetched=c.arg(3);
            if (slot==3 && !out) return stg_invalidpointer;
            if (slot==3 && count>1 && !fetched) return stg_invalidparameter;
            const auto list=remaining();
            Word n=0;
            for (;n<count && n<list.size();++n) {
                if (slot==3) write_stat(m,out+80*Va(n),entry(*list[n]),0,0);
                o->last=list[n]->name;
                o->begun=true;
            }
            if (slot==3) {
                if (n<count) {
                    const Bytes zero(80);
                    m.write(out+80*Va(n),zero.data(),zero.size());
                }
                if (fetched) m.write(fetched,n);
            }
            return n==count ? s_ok : s_false;
        }
        case 5:
            o->begun=false;
            o->last.clear();
            return s_ok;
        case 6: {
            if (!c.arg(1)) return stg_invalidpointer;
            auto copy=std::make_shared<Object>();
            copy->kind=Kind::enum_stat;
            copy->doc=o->doc;
            copy->node=o->node;
            copy->opened=true;
            copy->begun=o->begun;
            copy->last=o->last;
            m.write(c.arg(1),make(m,copy));
            return s_ok;
        }
        default: return e_notimpl;
        }
    }

    Word lockbytes_method(Call& c,const std::shared_ptr<Object>& o,unsigned slot) {
        auto& m=c.memory;
        auto& lock=*o->hlock;
        switch (slot) {
        case 3: case 4: { // ReadAt, WriteAt
            const auto offset=c.arg(1), buffer=c.arg(2), counter=c.arg(4);
            const auto count=Word(c.arg(3));
            if (counter) m.write<Word>(counter,0);
            if (!buffer) return stg_invalidpointer;
            if (slot==3) {
                const auto bytes=hglobal_read(m,lock,offset,count);
                if (!bytes.empty()) m.write(buffer,bytes.data(),bytes.size());
                if (counter) m.write(counter,Word(bytes.size()));
                return s_ok;
            }
            Bytes bytes(count);
            if (count) m.read(buffer,bytes.data(),count);
            if (offset>0x7fffffffu) return stg_mediumfull;
            if (const auto hr=hglobal_write(m,lock,offset,bytes.data(),bytes.size())) return hr;
            if (counter) m.write(counter,count);
            return s_ok;
        }
        case 5: return s_ok;
        case 6: return hglobal_resize(m,lock,c.arg(1));
        case 7: case 8: return stg_invalidfunction;
        case 9: {
            if (!c.arg(1)) return stg_invalidpointer;
            StatEntry s;
            s.type=3;
            s.size=lock.size;
            return write_stat(m,c.arg(1),s,0,1);
        }
        default: return e_notimpl;
        }
    }

    // Documents.
    struct Root {
        std::shared_ptr<File> file;
        Va lockbytes{};
        std::u16string path;
    };

    static Word check_root_mode(Word mode,bool create) {
        if (mode&~stgm_known) return stg_invalidflag;
        const auto access=mode&stgm_access, share=mode&stgm_share;
        if (access==3 || share>0x40) return stg_invalidflag;
        if ((mode&stgm_create) && (mode&stgm_convert)) return stg_invalidflag;
        if (create && !access) return stg_invalidflag;
        if (!create && (mode&stgm_deleteonrelease)) return stg_invalidfunction;
        if ((mode&stgm_priority) && (access || (mode&(stgm_transacted|stgm_simple|0x300000|stgm_deleteonrelease))))
            return stg_invalidflag;
        if (!create && (mode&stgm_deleteonrelease)) return stg_invalidfunction;
        if (!create && (mode&(stgm_create|stgm_convert))) return stg_invalidflag;
        if (mode&0x400000) {
            // Direct single-writer, multiple-reader: one writer denying
            // writes, readers sharing everything.
            if (mode&stgm_transacted) return stg_invalidflag;
            if (access ? share!=stgm_deny_write : share!=0x40) return stg_invalidflag;
            return 0;
        }
        if (!(mode&stgm_transacted) && share!=stgm_exclusive && !(access==0 && share==stgm_deny_write) &&
            !(mode&stgm_priority))
            return stg_invalidflag;
        return 0;
    }

    // Docfile sharing is enforced here, as Windows does with lock regions.
    // The host handle only denies writers, so a reader can always inspect
    // an open compound file.
    std::vector<std::weak_ptr<Doc>> docs;

    static bool denies_read(Word mode) { const auto s=mode&stgm_share; return s==0x10 || s==0x30; }
    static bool denies_write(Word mode) { const auto s=mode&stgm_share; return s==0x10 || s==0x20; }

    std::u16string full_path(std::u16string_view path) const {
        return owner.files_ ? owner.files_->full_path(path) : std::u16string(path);
    }

    void check_sharing(std::u16string_view full,Word mode,Doc* opening) {
        std::erase_if(docs,[](const auto& w) { return w.expired(); });
        const auto access=mode&stgm_access;
        for (const auto& weak : docs) {
            const auto d=weak.lock();
            if (!d->file || fold(d->path)!=fold(full)) continue;
            const auto other=d->mode;
            if (denies_read(other) || (access && denies_write(other)) || denies_read(mode) ||
                ((other&stgm_access) && denies_write(mode)))
                throw StgError{(other&stgm_share)==stgm_exclusive ? 0x80030020u : 0x80030021u};
            if (opening) {
                if (!d->current) d->current=std::make_shared<std::uint64_t>();
                opening->current=d->current;
            }
        }
    }

    std::shared_ptr<File> open_file(std::u16string_view path,Word mode,Word disposition,Doc* opening=nullptr) {
        if (!owner.files_) throw StgError{stg_filenotfound};
        check_sharing(full_path(path),mode,opening);
        const auto access=mode&stgm_access;
        const Word desired=0x80000000u|(access ? 0x40000000u : 0u);
        const Word share=denies_write(mode) ? 1 : 3;
        try { return owner.files_->open(path,desired,share,disposition,0x80); }
        catch (const FileError& e) {
            if (e.code==32) throw StgError{0x80030021}; // held by another writer
            throw StgError{stg_from_file(e.code)};
        }
    }

    Word publish_root(Call& c,const std::shared_ptr<Doc>& doc,Va out) {
        auto o=std::make_shared<Object>();
        o->kind=Kind::storage;
        o->doc=doc;
        o->root=true;
        o->mode=doc->mode;
        c.memory.write(out,make(c.memory,o));
        return 0;
    }

    void adopt_lockbytes(Call& c,Doc& doc,Va lockbytes) {
        if (auto lock=ours(lockbytes,Kind::lockbytes)) {
            ++lock->refs;
            doc.ours=lock;
        } else {
            vcall(c,lockbytes,1,{});
            doc.lockbytes=lockbytes;
        }
    }

    Word create_docfile(Call& c,std::optional<std::u16string> path,Va lockbytes,Word mode,Va out) {
        if (const auto hr=check_root_mode(mode,true)) return hr;
        auto doc=std::make_shared<Doc>();
        doc->mode=mode&~(stgm_create|stgm_convert);
        doc->transacted=mode&stgm_transacted;
        doc->root=std::make_shared<Node>();
        doc->root->type=5;
        doc->root->created=doc->root->modified=filetime_now();
        if (path) {
            doc->path=owner.files_ ? owner.files_->full_path(*path) : *path;
            doc->file=open_file(*path,mode,(mode&stgm_create) ? 2 : 1,doc.get());
            doc->remove=mode&stgm_deleteonrelease;
            docs.push_back(doc);
        } else if (lockbytes) adopt_lockbytes(c,*doc,lockbytes);
        if (doc->transacted) doc->snapshot=clone_tree(*doc->root);
        flush(c,*doc);
        return publish_root(c,doc,out);
    }

    Word open_docfile(Call& c,std::optional<std::u16string> path,Va lockbytes,Word mode,Va out) {
        if (const auto hr=check_root_mode(mode,false)) return hr;
        auto doc=std::make_shared<Doc>();
        doc->mode=mode;
        doc->transacted=mode&stgm_transacted;
        if (path) {
            doc->path=owner.files_ ? owner.files_->full_path(*path) : *path;
            doc->file=open_file(*path,mode,3,doc.get());
            docs.push_back(doc);
        } else adopt_lockbytes(c,*doc,lockbytes);
        try {
            const auto bytes=load(c,*doc);
            doc->root=read_cfb(bytes);
        } catch (...) {
            doc->file.reset();
            if (doc->ours) { auto lock=doc->ours; doc->ours.reset(); release(c,lock); }
            if (doc->lockbytes) vcall(c,doc->lockbytes,2,{});
            throw;
        }
        if (doc->transacted) doc->snapshot=clone_tree(*doc->root);
        if (doc->current) doc->generation=*doc->current;
        return publish_root(c,doc,out);
    }

    Word finish_ex(Call& c,Word status,Va riid,Va out) {
        if (status) return status;
        auto& m=c.memory;
        const auto object=m.read<Va>(out);
        const auto id=m.read<Guid>(riid);
        if (id==iid_storage || id==iid_unknown) return 0;
        const auto o=objects.at(object);
        m.write<Va>(out,0);
        Word hr=e_nointerface;
        if (id==iid_propset) {
            ++o->refs;
            m.write(out,object+8);
            hr=0;
        }
        release(c,o);
        return hr;
    }

    // Property sets.
    std::shared_ptr<Node> prop_stream(const std::shared_ptr<Node>& element) {
        if (element->type==2) return element;
        return element->find(u"CONTENTS");
    }

    static bool flags_of(const Section& s,Word& flags) {
        flags=0;
        if (s.codepage!=cp_unicode) flags|=propsetflag_ansi;
        if (s.case_sensitive) flags|=propsetflag_case;
        return true;
    }

    void commit_props(Object& o) {
        auto& set=*o.set;
        if (set.stream->removed) throw StgError{stg_reverted};
        PropFile file;
        if (!set.stream->data.empty()) {
            try { file=parse_props(set.stream->data); } catch (const StgError&) { file={}; }
        }
        file.clsid=set.clsid;
        bool placed=false;
        for (auto& s : file.sections) if (s.fmtid==set.fmtid) { s=set.section; placed=true; }
        if (!placed) {
            if (set.fmtid==fmtid_user && (file.sections.empty() || file.sections[0].fmtid!=fmtid_docsummary)) {
                Section summary;
                summary.fmtid=fmtid_docsummary;
                file.sections.insert(file.sections.begin(),summary);
            }
            if (set.fmtid==fmtid_docsummary) file.sections.insert(file.sections.begin(),set.section);
            else file.sections.push_back(set.section);
        }
        set.stream->data=serialize_props(file);
        set.parent->modified=filetime_now();
        o.doc->dirty=true;
        set.dirty=false;
    }

    Word open_propstg(Call& c,const std::shared_ptr<Object>& o,Guid fmtid,Va clsid,Word flags,Word mode,bool create,Va out) {
        auto& m=c.memory;
        const auto node=node_of(*o);
        if (node->removed) return stg_reverted;
        if ((mode&stgm_share)!=stgm_exclusive || (mode&stgm_access)==3) return stg_invalidflag;
        if ((mode&stgm_access)==1 || (create && (mode&stgm_access)!=2)) return stg_invalidflag;
        if (create && (flags&~Word(15))) return stg_invalidflag;
        if ((create || writable(mode)) && !writable(o->mode)) return stg_accessdenied;
        const auto name=fmtid_name(fmtid);
        auto element=node->find(name);
        auto set=std::make_shared<PropSet>();
        set->parent=node;
        set->fmtid=fmtid;
        set->mode=mode;
        PropFile file;
        if (element) {
            if (auto stream=prop_stream(element); stream && !stream->data.empty()) {
                try { file=parse_props(stream->data); }
                catch (const StgError&) { if (!create) throw; }
            }
        }
        const Section* existing=nullptr;
        for (const auto& s : file.sections) if (s.fmtid==fmtid) existing=&s;
        if (create) {
            const bool shared=fmtid==fmtid_user || fmtid==fmtid_docsummary;
            if ((shared ? existing!=nullptr : element!=nullptr) && !(mode&stgm_create)) return stg_filealreadyexists;
            if (element && (!shared || (flags&propsetflag_nonsimple)!=(element->type!=2 ? propsetflag_nonsimple : 0))) {
                detach(*node,element);
                element.reset();
                file={};
            }
            if (!element) {
                element=std::make_shared<Node>();
                element->name=name;
                if (flags&propsetflag_nonsimple) {
                    element->type=1;
                    element->created=element->modified=filetime_now();
                    auto contents=std::make_shared<Node>();
                    contents->name=u"CONTENTS";
                    contents->type=2;
                    element->children.push_back(contents);
                } else element->type=2;
                node->children.push_back(element);
            }
            set->section.fmtid=fmtid;
            set->section.codepage=(flags&propsetflag_ansi) ? 1252 : cp_unicode;
            set->section.case_sensitive=flags&propsetflag_case;
            set->clsid=clsid ? m.read<Guid>(clsid) : Guid{};
            set->flags=flags&(propsetflag_nonsimple|propsetflag_ansi|propsetflag_case);
            set->dirty=true;
        } else {
            if (!element || !existing) return stg_filenotfound;
            if (element->opens) return stg_accessdenied;
            set->section=*existing;
            set->clsid=file.clsid;
            flags_of(set->section,set->flags);
            if (element->type!=2) set->flags|=propsetflag_nonsimple;
        }
        set->element=element;
        set->stream=prop_stream(element);
        if (!set->stream) return stg_filenotfound;
        auto p=std::make_shared<Object>();
        p->kind=Kind::propstg;
        p->doc=o->doc;
        p->node=element;
        p->mode=mode&~stgm_create;
        p->opened=true;
        p->set=set;
        m.write(out,make(m,p));
        if (create) commit_props(*p);
        return 0;
    }

    Word propset_method(Call& c,const std::shared_ptr<Object>& o,unsigned slot) {
        auto& m=c.memory;
        switch (slot) {
        case 3: case 4: { // Create, Open
            const bool create=slot==3;
            const auto out=c.arg(create ? 5 : 3);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (!c.arg(1)) return e_invalidarg;
            if (!create && (Word(c.arg(2))&stgm_create)) return stg_invalidflag;
            const auto fmtid=m.read<Guid>(c.arg(1));
            return create ? open_propstg(c,o,fmtid,c.arg(2),Word(c.arg(3)),Word(c.arg(4)),true,out)
                          : open_propstg(c,o,fmtid,0,0,Word(c.arg(2)),false,out);
        }
        case 5: { // Delete
            if (!c.arg(1)) return stg_invalidpointer;
            const auto fmtid=m.read<Guid>(c.arg(1));
            const auto node=node_of(*o);
            if (!writable(o->mode)) return stg_accessdenied;
            const auto element=node->find(fmtid_name(fmtid));
            if (!element) return stg_filenotfound;
            if (fmtid==fmtid_user && element->type==2) {
                auto file=parse_props(element->data);
                const auto before=file.sections.size();
                std::erase_if(file.sections,[&](const Section& s) { return s.fmtid==fmtid_user; });
                if (file.sections.size()==before) return stg_filenotfound;
                element->data=serialize_props(file);
            } else detach(*node,element);
            touch(*o->doc,*node);
            return s_ok;
        }
        case 6: { // Enum
            if (!c.arg(1)) return e_invalidarg;
            m.write<Va>(c.arg(1),0);
            const auto node=node_of(*o);
            auto e=std::make_shared<Object>();
            e->kind=Kind::set_enum;
            for (const auto& child : node->children) {
                const auto id=name_fmtid(child->name);
                if (!id) continue;
                const auto stream=prop_stream(child);
                if (!stream) continue;
                PropFile file;
                try { file=parse_props(stream->data); } catch (const StgError&) { continue; }
                for (const auto& s : file.sections) {
                    if (s.fmtid!=*id) continue; // one entry per property set element
                    SetEntry entry;
                    entry.fmtid=s.fmtid;
                    entry.clsid=file.clsid;
                    flags_of(s,entry.flags);
                    if (child->type!=2) entry.flags|=propsetflag_nonsimple;
                    entry.mtime=child->modified;
                    entry.ctime=child->created;
                    e->sets.push_back(entry);
                }
            }
            m.write(c.arg(1),make(m,e));
            return s_ok;
        }
        default: return e_notimpl;
        }
    }

    Va sys_string(Call& c,std::u16string_view text) {
        const std::array<Va,2> args{0,text.size()};
        Call nested(c.memory,args);
        const auto p=vm.dispatch("SysAllocStringLen",nested).value_or(0);
        if (!p) throw std::bad_alloc();
        if (!text.empty()) c.memory.write(p,text.data(),text.size()*2);
        return p;
    }

    // Encode one PROPVARIANT element ([MS-OLEPS] 2.15). Scalars inside a
    // vector are packed; strings and the whole value are padded to 4 bytes.
    bool encode_item(Call& c,std::uint16_t vt,Va source,Bytes& out,std::uint16_t cp,bool vector) {
        auto& m=c.memory;
        switch (vt) {
        case 8: case 30: { // BSTR, LPSTR
            const auto p=m.read<Va>(source);
            if (!p) { append<Word>(out,0); return true; }
            std::u16string wide;
            std::string bytes;
            if (vt==8) {
                const auto length=m.read<Word>(p-4)/2;
                wide.resize(length);
                if (length) m.read(p,wide.data(),length*2);
                bytes=narrow(wide);
            } else {
                bytes=c.narrow(p);
                wide=widen(bytes);
            }
            if (cp==cp_unicode) {
                append<Word>(out,Word((wide.size()+1)*2));
                for (const auto ch : wide) append<std::uint16_t>(out,ch);
                append<std::uint16_t>(out,0);
            } else {
                append<Word>(out,Word(bytes.size()+1));
                out.insert(out.end(),bytes.begin(),bytes.end());
                out.push_back(0);
            }
            pad4(out);
            return true;
        }
        case 31: {
            const auto p=m.read<Va>(source);
            if (!p) { append<Word>(out,0); return true; }
            const auto text=c.wide(p);
            append<Word>(out,Word(text.size()+1));
            for (const auto ch : text) append<std::uint16_t>(out,ch);
            append<std::uint16_t>(out,0);
            pad4(out);
            return true;
        }
        case 12: {
            const auto inner=m.read<std::uint16_t>(source);
            if (inner&0x1000 || inner==12) return false;
            return encode_value(c,source,out,cp);
        }
        default: {
            const auto width=element_width(vt);
            if (!width) return false;
            const auto at=out.size();
            out.resize(at+width);
            m.read(source,out.data()+at,width);
            if (!vector) pad4(out);
            return true;
        }
        }
    }

    bool encode_value(Call& c,Va pv,Bytes& out,std::uint16_t cp) {
        auto& m=c.memory;
        const auto vt=m.read<std::uint16_t>(pv);
        append<std::uint16_t>(out,vt);
        append<std::uint16_t>(out,0);
        if (vt&0x1000) {
            const auto base=std::uint16_t(vt&0xfff);
            const auto width=element_width(base);
            if (!width) return false;
            const auto count=m.read<Word>(pv+8);
            const auto elements=m.read<Va>(pv+16);
            append<Word>(out,count);
            for (Word i=0;i<count;++i) if (!encode_item(c,base,elements+Va(i)*width,out,cp,true)) return false;
            pad4(out);
            return true;
        }
        switch (vt) {
        case 0: case 1: return true;
        case 65: { // BLOB
            const auto size=m.read<Word>(pv+8);
            const auto data=m.read<Va>(pv+16);
            append<Word>(out,size);
            const auto at=out.size();
            out.resize(at+size);
            if (size) m.read(data,out.data()+at,size);
            pad4(out);
            return true;
        }
        case 71: { // CF
            const auto clip=m.read<Va>(pv+8);
            if (!clip) return false;
            const auto size=m.read<Word>(clip);
            if (size<4) return false;
            append<Word>(out,size);
            append<Word>(out,m.read<Word>(clip+4));
            const auto at=out.size();
            out.resize(at+size-4);
            if (size>4) m.read(m.read<Va>(clip+8),out.data()+at,size-4);
            pad4(out);
            return true;
        }
        case 72: {
            const auto p=m.read<Va>(pv+8);
            if (!p) return false;
            const auto at=out.size();
            out.resize(at+16);
            m.read(p,out.data()+at,16);
            return true;
        }
        case 12: case 14: return false;
        default: return encode_item(c,vt,pv+8,out,cp,false);
        }
    }

    void decode_item(Call& c,std::uint16_t vt,const Bytes& raw,std::size_t& at,Va dest,std::uint16_t cp) {
        auto& m=c.memory;
        auto align=[&] { at=(at+3)&~std::size_t(3); };
        switch (vt) {
        case 8: case 30: {
            const auto size=get<Word>(raw,at);
            at+=4;
            if (size>raw.size()-std::min(at,raw.size())) throw StgError{stg_docfilecorrupt};
            std::u16string wide;
            std::string bytes;
            if (cp==cp_unicode) {
                for (Word i=0;i+1<size;i+=2) wide+=char16_t(get<std::uint16_t>(raw,at+i));
                while (!wide.empty() && !wide.back()) wide.pop_back();
                bytes=narrow(wide);
            } else {
                bytes.assign(raw.begin()+at,raw.begin()+at+size);
                while (!bytes.empty() && !bytes.back()) bytes.pop_back();
                wide=widen(bytes);
            }
            at+=size;
            align();
            if (vt==8) { m.write(dest,sys_string(c,wide)); return; }
            const auto p=task(m,bytes.size()+1);
            if (!p) throw std::bad_alloc();
            m.write(p,bytes.data(),bytes.size());
            m.write<std::uint8_t>(p+bytes.size(),0);
            m.write(dest,p);
            return;
        }
        case 31: {
            const auto length=get<Word>(raw,at);
            at+=4;
            if (length>raw.size()) throw StgError{stg_docfilecorrupt};
            std::u16string text;
            for (Word i=0;i<length;++i) text+=char16_t(get<std::uint16_t>(raw,at+2*i));
            at+=std::size_t(length)*2;
            align();
            while (!text.empty() && !text.back()) text.pop_back();
            m.write(dest,task_wide(m,text));
            return;
        }
        case 12: decode_value(c,raw,at,dest,cp); return;
        default: {
            const auto width=element_width(vt);
            if (!width || at+width>raw.size()) throw StgError{stg_docfilecorrupt};
            m.write(dest,raw.data()+at,width);
            at+=width;
        }
        }
    }

    void decode_value(Call& c,const Bytes& raw,std::size_t& at,Va pv,std::uint16_t cp) {
        auto& m=c.memory;
        const auto vt=get<std::uint16_t>(raw,at);
        at+=4;
        const Bytes zero(24);
        m.write(pv,zero.data(),24);
        if (vt&0x1000) {
            const auto base=std::uint16_t(vt&0xfff);
            const auto width=element_width(base);
            const auto count=get<Word>(raw,at);
            at+=4;
            if (!width || count>raw.size()) throw StgError{stg_docfilecorrupt};
            const auto elements=task(m,std::max<std::size_t>(std::size_t(count)*width,1));
            if (!elements) throw std::bad_alloc();
            const Bytes clear(std::size_t(count)*width);
            if (count) m.write(elements,clear.data(),clear.size());
            for (Word i=0;i<count;++i) decode_item(c,base,raw,at,elements+Va(i)*width,cp);
            at=(at+3)&~std::size_t(3);
            m.write(pv,vt);
            m.write<Word>(pv+8,count);
            m.write(pv+16,elements);
            return;
        }
        switch (vt) {
        case 0: case 1: break;
        case 65: {
            const auto size=get<Word>(raw,at);
            at+=4;
            if (size>raw.size()-std::min(at,raw.size())) throw StgError{stg_docfilecorrupt};
            const auto p=task(m,std::max<Word>(size,1));
            if (!p) throw std::bad_alloc();
            if (size) m.write(p,raw.data()+at,size);
            at+=size;
            m.write<Word>(pv+8,size);
            m.write(pv+16,p);
            break;
        }
        case 71: {
            const auto size=get<Word>(raw,at);
            const auto format=get<Word>(raw,at+4);
            if (size<4 || size>raw.size()-std::min(at+4,raw.size())) throw StgError{stg_docfilecorrupt};
            const auto clip=task(m,16);
            const auto data=task(m,std::max<Word>(size-4,1));
            if (!clip || !data) throw std::bad_alloc();
            m.write(data,raw.data()+at+8,size-4);
            m.write<Word>(clip,size);
            m.write<Word>(clip+4,format);
            m.write(clip+8,data);
            at+=4+size;
            m.write(pv+8,clip);
            break;
        }
        case 72: {
            if (at+16>raw.size()) throw StgError{stg_docfilecorrupt};
            const auto p=task(m,16);
            if (!p) throw std::bad_alloc();
            m.write(p,raw.data()+at,16);
            at+=16;
            m.write(pv+8,p);
            break;
        }
        default: decode_item(c,vt,raw,at,pv+8,cp); break;
        }
        m.write(pv,vt);
    }

    std::optional<Word> resolve(const Section& s,Memory& m,Va spec,Call& c) {
        const auto kind=m.read<Word>(spec);
        if (kind==1) return m.read<Word>(spec+8);
        if (kind!=0) throw StgError{stg_invalidparameter};
        const auto p=m.read<Va>(spec+8);
        if (!p) throw StgError{stg_invalidparameter};
        const auto name=c.wide(p);
        for (const auto& [id,text] : s.names)
            if (s.case_sensitive ? text==name : fold(text)==fold(name)) return id;
        return std::nullopt;
    }

    Bytes special(const Section& s,Word id) {
        Bytes v;
        if (id==1) {
            append<std::uint16_t>(v,2);
            append<std::uint16_t>(v,0);
            append<std::int16_t>(v,std::int16_t(s.codepage));
        } else if (id==0x80000000u && s.has_locale) {
            append<std::uint16_t>(v,19);
            append<std::uint16_t>(v,0);
            append<Word>(v,s.locale);
        } else if (id==0x80000003u && s.case_sensitive) {
            append<std::uint16_t>(v,19);
            append<std::uint16_t>(v,0);
            append<Word>(v,1);
        }
        return v;
    }

    Word propstg_method(Call& c,const std::shared_ptr<Object>& o,unsigned slot) {
        auto& m=c.memory;
        auto& set=*o->set;
        auto& s=set.section;
        if (set.stream->removed) return stg_reverted;
        switch (slot) {
        case 3: { // ReadMultiple
            const Word count=Word(c.arg(1)); const Va specs=c.arg(2), values=c.arg(3);
            if (!count) return s_false;
            if (!specs || !values) return e_invalidarg;
            bool found=false;
            for (Word i=0;i<count;++i) {
                const auto pv=values+24*Va(i);
                const Bytes zero(24);
                m.write(pv,zero.data(),24);
                const auto id=resolve(s,m,specs+16*Va(i),c);
                if (!id) continue;
                Bytes raw;
                if (const auto it=s.values.find(*id); it!=s.values.end()) raw=it->second;
                else raw=special(s,*id);
                if (raw.empty()) continue;
                std::size_t at=0;
                decode_value(c,raw,at,pv,s.codepage);
                found=true;
            }
            return found ? s_ok : s_false;
        }
        case 4: { // WriteMultiple
            const Word count=Word(c.arg(1)); const Va specs=c.arg(2), values=c.arg(3);
            const auto first=Word(c.arg(4));
            if (!count) return s_ok;
            if (!specs || !values) return e_invalidarg;
            if (!writable(set.mode)) return stg_accessdenied;
            for (Word i=0;i<count;++i) {
                const auto spec=specs+16*Va(i), pv=values+24*Va(i);
                auto id=resolve(s,m,spec,c);
                if (!id) {
                    if (first<2 || first>=0x80000000u) return stg_invalidparameter;
                    Word next=first;
                    while (s.values.contains(next) || s.names.contains(next)) ++next;
                    s.names[next]=c.wide(m.read<Va>(spec+8));
                    id=next;
                }
                const auto vt=m.read<std::uint16_t>(pv);
                if (*id==0 || *id==0xffffffffu) return stg_invalidparameter;
                if (*id==1) {
                    if (vt!=2) return stg_invalidparameter;
                    if (!s.values.empty() || !s.names.empty()) return stg_invalidparameter;
                    s.codepage=m.read<std::uint16_t>(pv+8);
                    continue;
                }
                if (*id==0x80000000u) {
                    if (vt!=19) return stg_invalidparameter;
                    s.locale=m.read<Word>(pv+8);
                    s.has_locale=true;
                    continue;
                }
                if (*id==0x80000003u) { // PID_BEHAVIOR
                    if (vt!=19) return stg_invalidparameter;
                    s.case_sensitive=m.read<Word>(pv+8)&1;
                    continue;
                }
                if (*id>0x80000000u) return stg_invalidparameter;
                if (vt==0) { s.values.erase(*id); continue; }
                Bytes raw;
                if (!encode_value(c,pv,raw,s.codepage)) return stg_invalidparameter;
                s.values[*id]=raw;
            }
            set.dirty=true;
            return s_ok;
        }
        case 5: { // DeleteMultiple
            const Word count=Word(c.arg(1)); const Va specs=c.arg(2);
            if (count && !specs) return e_invalidarg;
            if (!writable(set.mode)) return stg_accessdenied;
            for (Word i=0;i<count;++i) {
                const auto id=resolve(s,m,specs+16*Va(i),c);
                if (!id) continue;
                if (*id==0 || *id==1) return stg_invalidparameter;
                s.values.erase(*id);
            }
            set.dirty=true;
            return s_ok;
        }
        case 6: { // ReadPropertyNames
            const Word count=Word(c.arg(1)); const Va ids=c.arg(2), names=c.arg(3);
            if (!count) return s_false;
            if (!ids || !names) return stg_invalidpointer;
            bool found=false;
            for (Word i=0;i<count;++i) {
                m.write<Va>(names+8*Va(i),0);
                const auto it=s.names.find(m.read<Word>(ids+4*Va(i)));
                if (it==s.names.end()) continue;
                m.write(names+8*Va(i),task_wide(m,it->second));
                found=true;
            }
            return found ? s_ok : s_false;
        }
        case 7: { // WritePropertyNames
            const Word count=Word(c.arg(1)); const Va ids=c.arg(2), names=c.arg(3);
            if (count && (!ids || !names)) return stg_invalidpointer;
            if (!writable(set.mode)) return stg_accessdenied;
            for (Word i=0;i<count;++i) {
                const auto id=m.read<Word>(ids+4*Va(i));
                const auto p=m.read<Va>(names+8*Va(i));
                if (id<2 || id>=0x80000000u || !p) return stg_invalidparameter;
                s.names[id]=c.wide(p);
            }
            set.dirty=true;
            return s_ok;
        }
        case 8: { // DeletePropertyNames
            const Word count=Word(c.arg(1)); const Va ids=c.arg(2);
            if (count && !ids) return stg_invalidpointer;
            if (!writable(set.mode)) return stg_accessdenied;
            for (Word i=0;i<count;++i) s.names.erase(m.read<Word>(ids+4*Va(i)));
            set.dirty=true;
            return s_ok;
        }
        case 9: // Commit
            if (!writable(set.mode)) return s_ok;
            commit_props(*o);
            flush_direct(c,*o->doc);
            return s_ok;
        case 10: { // Revert
            if (set.stream->data.empty()) return s_ok;
            const auto file=parse_props(set.stream->data);
            for (const auto& section : file.sections) if (section.fmtid==set.fmtid) s=section;
            set.dirty=false;
            return s_ok;
        }
        case 11: { // Enum
            if (!c.arg(1)) return stg_invalidpointer;
            m.write<Va>(c.arg(1),0);
            auto e=std::make_shared<Object>();
            e->kind=Kind::prop_enum;
            for (const auto& [id,raw] : s.values) {
                if (id<2 || id>=0x80000000u) continue;
                PropEntry entry;
                entry.id=id;
                entry.vt=get<std::uint16_t>(raw,0);
                if (const auto it=s.names.find(id); it!=s.names.end()) {
                    entry.name=it->second;
                    entry.named=true;
                }
                e->props.push_back(entry);
            }
            m.write(c.arg(1),make(m,e));
            return s_ok;
        }
        case 12: // SetTimes
            if (c.arg(1)) set.element->created=m.read<std::uint64_t>(c.arg(1));
            if (c.arg(3)) set.element->modified=m.read<std::uint64_t>(c.arg(3));
            o->doc->dirty=true;
            return s_ok;
        case 13: // SetClass
            if (!c.arg(1)) return stg_invalidpointer;
            if (!writable(set.mode)) return stg_accessdenied;
            set.clsid=m.read<Guid>(c.arg(1));
            set.dirty=true;
            return s_ok;
        case 14: { // Stat
            if (!c.arg(1)) return stg_invalidpointer;
            Bytes raw(64);
            std::memcpy(raw.data(),set.fmtid.data(),16);
            std::memcpy(raw.data()+16,set.clsid.data(),16);
            put<Word>(raw,32,set.flags);
            put<std::uint64_t>(raw,36,set.element->modified);
            put<std::uint64_t>(raw,44,set.element->created);
            put<Word>(raw,60,0x0002000a);
            m.write(c.arg(1),raw.data(),raw.size());
            return s_ok;
        }
        default: return e_notimpl;
        }
    }

    Word method(Call& c,char letter,unsigned slot) {
        const auto self=c.arg(0);
        const auto it=objects.find(self);
        if (it==objects.end()) return slot<3 ? 0 : e_invalidarg;
        const auto o=it->second;
        Kind iface=o->kind;
        if (letter=='P') iface=Kind::propset;
        if (letter=='W') iface=Kind::writer;
        if (slot==0) return query(c,o,iface);
        if (slot==1) return ++o->refs;
        if (slot==2) return release(c,o);
        if (o->reverted) return stg_reverted;
        auto& m=c.memory;
        switch (letter) {
        case 'S': return storage_method(c,o,slot);
        case 'P': return propset_method(c,o,slot);
        case 'W': // IDirectWriterLock: one writer per document in this process.
            if (slot==3) { o->writer=true; return s_ok; }
            if (slot==4) { if (!o->writer) return 0x80030108; o->writer=false; return s_ok; } // STG_E_NOTLOCKED
            if (slot==5) return o->writer ? s_ok : s_false;
            return e_notimpl;
        case 'T': return stream_method(c,o,slot);
        case 'L': return lockbytes_method(c,o,slot);
        case 'Q': return propstg_method(c,o,slot);
        case 'E': return stat_enum(c,o,slot);
        case 'R':
            return enum_method(c,o,slot,o->props,16,[&](Memory& mem,Va out,const PropEntry& p) {
                Bytes raw(16);
                if (p.named) put<Va>(raw,0,task_wide(mem,p.name));
                put<Word>(raw,8,p.id);
                put<std::uint16_t>(raw,12,p.vt);
                mem.write(out,raw.data(),raw.size());
            });
        case 'N':
            return enum_method(c,o,slot,o->sets,64,[&](Memory& mem,Va out,const SetEntry& e) {
                Bytes raw(64);
                std::memcpy(raw.data(),e.fmtid.data(),16);
                std::memcpy(raw.data()+16,e.clsid.data(),16);
                put<Word>(raw,32,e.flags);
                put<std::uint64_t>(raw,36,e.mtime);
                put<std::uint64_t>(raw,44,e.ctime);
                put<Word>(raw,60,0x0002000a);
                mem.write(out,raw.data(),raw.size());
            });
        default: (void)m; return e_notimpl;
        }
    }

    std::optional<std::u16string> path_arg(Call& c,Va address) {
        if (!address) return std::nullopt;
        return stream_files::name(c,address);
    }

    // Read the class and user type from a storage. Application storages are
    // reached through their vtables.
    Word class_storage(Call& c,std::string_view name) {
        auto& m=c.memory;
        const auto storage=c.arg(0);
        if (name=="ReadClassStg") {
            if (!storage || !c.arg(1)) return e_invalidarg;
            m.write(c.arg(1),Guid{});
            if (const auto o=ours(storage,Kind::storage)) {
                m.write(c.arg(1),node_of(*o)->clsid);
                return 0;
            }
            Scratch stat(vm,80);
            const auto hr=Word(vcall(c,storage,17,{stat.address,1}));
            if (!(hr>>31)) m.write(c.arg(1),m.read<Guid>(stat.address+56));
            return hr;
        }
        if (!storage) return e_invalidarg;
        if (!c.arg(1)) return stg_invalidpointer;
        return Word(vcall(c,storage,15,{c.arg(1)}));
    }

    static void ansi(Bytes& out,std::string_view text) {
        if (text.empty()) { append<Word>(out,0); return; }
        append<Word>(out,Word(text.size()+1));
        out.insert(out.end(),text.begin(),text.end());
        out.push_back(0);
    }
    static void unicode(Bytes& out,std::u16string_view text) {
        if (text.empty()) { append<Word>(out,0); return; }
        append<Word>(out,Word(text.size()+1));
        for (const auto ch : text) append<std::uint16_t>(out,ch);
        append<std::uint16_t>(out,0);
    }

    // [MS-OLEDS] 2.3.8 CompObjStream.
    Word user_type(Call& c,std::string_view name) {
        auto& m=c.memory;
        const auto o=ours(c.arg(0),Kind::storage);
        if (!c.arg(0)) return e_invalidarg;
        if (!o) return e_notimpl;
        const auto node=node_of(*o);
        if (node->removed) return stg_reverted;
        if (name=="WriteFmtUserTypeStg") {
            if (!writable(o->mode)) return stg_accessdenied;
            const auto format=Word(c.arg(1));
            const auto type=c.arg(2) ? c.wide(c.arg(2)) : std::u16string{};
            Bytes out;
            append<Word>(out,0xfffe0001u);
            append<Word>(out,0x00000a03u);
            append<Word>(out,0xffffffffu);
            out.insert(out.end(),node->clsid.begin(),node->clsid.end());
            ansi(out,narrow(type));
            if (!format) append<Word>(out,0);
            else { append<Word>(out,0xffffffffu); append<Word>(out,format); }
            append<Word>(out,0);
            append<Word>(out,0x71b239f4u);
            unicode(out,type);
            if (!format) append<Word>(out,0);
            else { append<Word>(out,0xfffffffeu); append<Word>(out,format); }
            append<Word>(out,0);
            auto stream=node->find(u"\001CompObj");
            if (stream && stream->opens) return stg_accessdenied;
            if (!stream) {
                stream=std::make_shared<Node>();
                stream->name=u"\001CompObj";
                stream->type=2;
                node->children.push_back(stream);
            }
            stream->data=std::move(out);
            touch(*o->doc,*node);
            flush_direct(c,*o->doc);
            return 0;
        }
        if (c.arg(1)) m.write<Word>(c.arg(1),0);
        if (c.arg(2)) m.write<Va>(c.arg(2),0);
        const auto stream=node->find(u"\001CompObj");
        if (!stream || stream->type!=2) return stg_filenotfound;
        const auto& b=stream->data;
        try {
            std::size_t at=28;
            auto ansi_string=[&] {
                const auto length=get<Word>(b,at);
                at+=4;
                if (length>b.size()-std::min(at,b.size())) throw StgError{stg_docfilecorrupt};
                std::string text(b.begin()+at,b.begin()+at+length);
                at+=length;
                while (!text.empty() && !text.back()) text.pop_back();
                return text;
            };
            auto format=[&](bool wide) -> Word {
                const auto marker=get<Word>(b,at);
                at+=4;
                if (!marker) return 0;
                if (marker==0xffffffffu || marker==0xfffffffeu) { at+=4; return get<Word>(b,at-4); }
                at+=std::size_t(marker)*(wide ? 2 : 1);
                return 0;
            };
            std::u16string type=widen(ansi_string());
            Word cf=format(false);
            ansi_string();
            if (at+4<=b.size() && get<Word>(b,at)==0x71b239f4u) {
                at+=4;
                const auto length=get<Word>(b,at);
                at+=4;
                std::u16string wide;
                for (Word i=0;i<length;++i) wide+=char16_t(get<std::uint16_t>(b,at+2*i));
                at+=std::size_t(length)*2;
                while (!wide.empty() && !wide.back()) wide.pop_back();
                type=wide;
                if (const auto unicode_format=format(true)) cf=unicode_format;
            }
            if (c.arg(1)) m.write(c.arg(1),cf);
            if (c.arg(2)) m.write(c.arg(2),task_wide(m,type));
        } catch (const StgError&) { return stg_docfilecorrupt; }
        return 0;
    }

    // [MS-OLEDS] 2.3.3 OLEStream ("\1Ole"). Bit 2 of Flags is the convert bit.
    Word convert_bit(Call& c,bool set) {
        const auto o=ours(c.arg(0),Kind::storage);
        if (!c.arg(0)) return e_invalidarg;
        if (!o) return e_notimpl;
        const auto node=node_of(*o);
        if (node->removed) return stg_reverted;
        auto stream=node->find(u"\001Ole");
        constexpr Word convert=4;
        if (!set) {
            if (!stream || stream->type!=2) return stg_filenotfound;
            if (stream->data.size()<8) return stg_docfilecorrupt;
            return (get<Word>(stream->data,4)&convert) ? s_ok : s_false;
        }
        if (!writable(o->mode)) return stg_accessdenied;
        if (!stream) {
            stream=std::make_shared<Node>();
            stream->name=u"\001Ole";
            stream->type=2;
            node->children.push_back(stream);
        }
        if (stream->data.size()<20) {
            stream->data.resize(20);
            put<Word>(stream->data,0,0x02000001u);
        }
        auto flags=get<Word>(stream->data,4);
        flags=c.arg(1) ? flags|convert : flags&~convert;
        put<Word>(stream->data,4,flags);
        touch(*o->doc,*node);
        flush_direct(c,*o->doc);
        return s_ok;
    }

    Word api(Call& c,std::string_view name) {
        auto& m=c.memory;
        if (name=="CreateILockBytesOnHGlobal") {
            const auto out=c.arg(2);
            if (!out) return e_invalidarg;
            m.write<Va>(out,0);
            auto lock=std::make_shared<HLock>();
            lock->handle=c.arg(0);
            if (!lock->handle) {
                lock->handle=global(m,"GlobalAlloc",0x2,0);
                if (!lock->handle) return stg_insufficientmemory;
                lock->owner=true;
            } else {
                lock->size=global(m,"GlobalSize",lock->handle);
                lock->owner=c.arg(1)!=0;
            }
            if (c.arg(1)) lock->owner=true;
            auto o=std::make_shared<Object>();
            o->kind=Kind::lockbytes;
            o->hlock=lock;
            m.write(out,make(m,o));
            return 0;
        }
        if (name=="GetHGlobalFromILockBytes") {
            if (!c.arg(1)) return e_invalidarg;
            m.write<Va>(c.arg(1),0);
            const auto o=ours(c.arg(0),Kind::lockbytes);
            if (!o) return e_invalidarg;
            m.write(c.arg(1),o->hlock->handle);
            return 0;
        }
        if (name=="StgIsStorageFile") {
            const auto path=path_arg(c,c.arg(0));
            if (!path) return stg_invalidname;
            auto file=open_file(*path,0x40,3);
            std::array<std::uint8_t,8> head{};
            if (file->read_at(head.data(),8,0)!=8 || head!=signature) return s_false;
            return s_ok;
        }
        if (name=="StgIsStorageILockBytes") {
            if (!c.arg(0)) return stg_invalidpointer;
            if (const auto o=ours(c.arg(0),Kind::lockbytes)) {
                const auto head=hglobal_read(m,*o->hlock,0,8);
                return head.size()==8 && std::equal(head.begin(),head.end(),signature.begin()) ? s_ok : s_false;
            }
            Scratch buffer(vm,16);
            const auto hr=Word(vcall(c,c.arg(0),3,{0,buffer.address+8,8,buffer.address}));
            if (hr>>31) return hr;
            if (m.read<Word>(buffer.address)!=8) return s_false;
            return m.read<std::array<std::uint8_t,8>>(buffer.address+8)==signature ? s_ok : s_false;
        }
        if (name=="StgCreateDocfile") {
            const auto out=c.arg(3);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (Word(c.arg(2))) return stg_invalidparameter;
            auto mode=Word(c.arg(1));
            const auto path=path_arg(c,c.arg(0));
            if (!path) mode|=stgm_deleteonrelease;
            return create_docfile(c,path,0,mode,out);
        }
        if (name=="StgCreateStorageEx") {
            const auto riid=c.arg(6), out=c.arg(7);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (!riid) return stg_invalidpointer;
            const auto format=Word(c.arg(2));
            if (format!=0 && format!=5) return stg_invalidparameter;
            auto mode=Word(c.arg(1));
            const auto path=path_arg(c,c.arg(0));
            if (!path) mode|=stgm_deleteonrelease;
            return finish_ex(c,create_docfile(c,path,0,mode,out),riid,out);
        }
        if (name=="StgOpenStorage" || name=="StgOpenStorageEx") {
            const bool ex=name=="StgOpenStorageEx";
            const auto out=c.arg(ex ? 7 : 5);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            auto path=path_arg(c,c.arg(0));
            if (!path && !ex && c.arg(1)) {
                // A priority-mode root names the file; it is released here.
                const auto priority=ours(c.arg(1),Kind::storage);
                if (!priority || !priority->root || !priority->doc->file) return stg_invalidparameter;
                path=priority->doc->path;
                release(c,priority);
            }
            if (!path) return stg_invalidname;
            if (ex) {
                const auto format=Word(c.arg(2));
                if (format!=0 && format!=4 && format!=5) return stg_invalidparameter;
                if (!c.arg(6)) return stg_invalidpointer;
                return finish_ex(c,open_docfile(c,path,0,Word(c.arg(1)),out),c.arg(6),out);
            }
            if (Word(c.arg(4))) return stg_invalidparameter;
            return open_docfile(c,path,0,Word(c.arg(2)),out);
        }
        if (name=="StgCreateDocfileOnILockBytes") {
            const auto out=c.arg(3);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (!c.arg(0)) return stg_invalidpointer;
            if (Word(c.arg(2))) return stg_invalidparameter;
            return create_docfile(c,std::nullopt,c.arg(0),Word(c.arg(1)),out);
        }
        if (name=="StgOpenStorageOnILockBytes") {
            const auto out=c.arg(5);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (!c.arg(0)) return stg_invalidpointer;
            if (Word(c.arg(4))) return stg_invalidparameter;
            return open_docfile(c,std::nullopt,c.arg(0),Word(c.arg(2)),out);
        }
        if (name=="ReadClassStg" || name=="WriteClassStg") return class_storage(c,name);
        if (name=="ReadFmtUserTypeStg" || name=="WriteFmtUserTypeStg") return user_type(c,name);
        if (name=="GetConvertStg" || name=="SetConvertStg") return convert_bit(c,name=="SetConvertStg");
        if (name=="StgSetTimes") {
            const auto path=path_arg(c,c.arg(0));
            if (!path) return stg_invalidname;
            auto doc=std::make_shared<Doc>();
            doc->file=open_file(*path,0x12,3,doc.get());
            doc->root=read_cfb(load(c,*doc));
            if (c.arg(1)) doc->root->created=m.read<std::uint64_t>(c.arg(1));
            if (c.arg(3)) doc->root->modified=m.read<std::uint64_t>(c.arg(3));
            flush(c,*doc);
            return 0;
        }
        if (name=="FmtIdToPropStgName") {
            if (!c.arg(0) || !c.arg(1)) return e_invalidarg;
            const auto text=fmtid_name(m.read<Guid>(c.arg(0)));
            m.write(c.arg(1),text.data(),text.size()*2);
            m.write<char16_t>(c.arg(1)+text.size()*2,0);
            return 0;
        }
        if (name=="PropStgNameToFmtId") {
            if (!c.arg(1)) return e_invalidarg;
            if (!c.arg(0)) return stg_invalidname;
            const auto id=name_fmtid(c.wide(c.arg(0),64));
            if (!id) return stg_invalidname;
            m.write(c.arg(1),*id);
            return 0;
        }
        if (name=="StgCreatePropSetStg") {
            const auto out=c.arg(2);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (Word(c.arg(1))) return stg_invalidparameter;
            const auto o=ours(c.arg(0),Kind::storage);
            if (!o) return c.arg(0) ? e_notimpl : stg_invalidpointer;
            ++o->refs;
            m.write(out,o->self+8);
            return 0;
        }
        if (name=="StgCreatePropStg" || name=="StgOpenPropStg") {
            // https://learn.microsoft.com/windows/win32/api/coml2api/nf-coml2api-stgcreatepropstg
            // A simple set is the whole stream; a non-simple set is the
            // CONTENTS stream of the storage.
            const bool create=name=="StgCreatePropStg";
            const auto out=c.arg(create ? 5 : 4);
            if (!out) return stg_invalidpointer;
            m.write<Va>(out,0);
            if (!c.arg(0) || !c.arg(1)) return e_invalidarg;
            const auto fmtid=m.read<Guid>(c.arg(1));
            const auto flags=Word(c.arg(create ? 3 : 2));
            std::shared_ptr<Object> holder=ours(c.arg(0),Kind::stream);
            std::shared_ptr<Node> stream,element;
            if (holder) {
                if (flags&propsetflag_nonsimple) return stg_invalidparameter;
                stream=element=holder->node;
            } else if ((holder=ours(c.arg(0),Kind::storage))) {
                if (!(flags&propsetflag_nonsimple)) return stg_invalidparameter;
                element=node_of(*holder);
                stream=element->find(u"CONTENTS");
                if (!stream && create) {
                    stream=std::make_shared<Node>();
                    stream->name=u"CONTENTS";
                    stream->type=2;
                    element->children.push_back(stream);
                }
                if (!stream) return stg_filenotfound;
            } else return e_notimpl;
            if (holder->reverted || element->removed) return stg_reverted;
            auto set=std::make_shared<PropSet>();
            set->parent=element;
            set->element=element;
            set->stream=stream;
            set->fmtid=fmtid;
            set->mode=holder->mode;
            if (create) {
                set->section.fmtid=fmtid;
                set->section.codepage=(flags&propsetflag_ansi) ? 1252 : cp_unicode;
                set->section.case_sensitive=flags&propsetflag_case;
                set->clsid=c.arg(2) ? m.read<Guid>(c.arg(2)) : Guid{};
                set->flags=flags&(propsetflag_nonsimple|propsetflag_ansi|propsetflag_case);
                set->dirty=true;
                Bytes().swap(stream->data);
            } else {
                const auto file=parse_props(stream->data);
                const Section* found=nullptr;
                for (const auto& section : file.sections) if (section.fmtid==fmtid) found=&section;
                if (!found) return stg_filenotfound;
                set->section=*found;
                set->clsid=file.clsid;
                flags_of(set->section,set->flags);
                set->flags|=flags&propsetflag_nonsimple;
            }
            auto p=std::make_shared<Object>();
            p->kind=Kind::propstg;
            p->doc=holder->doc;
            p->node=element;
            p->mode=holder->mode;
            p->set=set;
            m.write(out,make(m,p));
            if (create) commit_props(*p);
            return 0;
        }
        return e_notimpl;
    }

    Va invoke(std::string_view name,Call& c) {
        std::lock_guard lock(mutex);
        if (!name.starts_with(prefix)) return api(c,name);
        name.remove_prefix(prefix.size());
        if (name.size()<3 || name[1]!='.') return e_invalidarg;
        const char letter=name[0];
        unsigned slot=0;
        for (const auto ch : name.substr(2)) slot=slot*10+unsigned(ch-'0');
        return method(c,letter,slot);
    }
};

bool Com::storage_supports(std::string_view name) {
    constexpr std::string_view api[]{
        "StgCreateDocfile","StgCreateStorageEx","StgOpenStorage","StgOpenStorageEx","StgIsStorageFile",
        "StgIsStorageILockBytes","CreateILockBytesOnHGlobal","GetHGlobalFromILockBytes",
        "StgCreateDocfileOnILockBytes","StgOpenStorageOnILockBytes","ReadClassStg","WriteClassStg",
        "ReadFmtUserTypeStg","WriteFmtUserTypeStg","StgSetTimes","FmtIdToPropStgName","PropStgNameToFmtId",
        "StgCreatePropSetStg","StgCreatePropStg","StgOpenPropStg","GetConvertStg","SetConvertStg"
    };
    return std::ranges::find(api,name)!=std::end(api);
}

void Com::bind_storage(const RegisterService& service) {
    storages_=std::make_shared<Storages>(*this);
    for (const auto& k : kinds) {
        auto& slots=storages_->services[k.letter];
        for (unsigned i=0;i<k.slots;++i)
            slots.push_back(service(std::string(prefix)+k.letter+"."+std::to_string(i)));
    }
}

Va Com::storage_call(std::string_view name,Call& c) {
    if (!storages_) return e_notimpl;
    try { return storages_->invoke(name,c); }
    catch (const StgError& e) { return e.code; }
    catch (const FileError& e) { return stg_from_file(e.code); }
    catch (const MemoryFault&) { return stg_invalidpointer; }
    catch (const std::bad_alloc&) { return stg_insufficientmemory; }
    catch (const std::out_of_range&) { return e_invalidarg; }
}

} // namespace transmute::win64
