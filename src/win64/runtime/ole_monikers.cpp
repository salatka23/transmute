// The system monikers of OLE32: file, item, anti, pointer, class and generic
// composite, with the functions that make, parse and bind them. Written from
// the IMoniker pages of Microsoft Learn; the stream form of a file moniker is
// [MS-OSHARED] 2.3.7.8. Hash values and comparison data, which several
// programs share through the running object table, follow the conformance
// tests.
#include "win64/runtime/ole_objects.hpp"

#include <map>

namespace transmute::win64 {
namespace {

using namespace ole;
using service::Bytes;
using String = std::u16string;
using View = std::u16string_view;
constexpr std::string_view P = "ole.monikers", O = "ole32.dll", K = "kernel32.dll";
constexpr Dword to_self = 0x401e2, is_me = 0x401e4, is_him = 0x401e5, is_us = 0x401e6, need_generic = 0x800401e2, unavailable = 0x800401e3,
                bad_syntax = 0x800401e4, no_extension = 0x800401e6, not_bindable = 0x800401e8, cannot_open = 0x800401ea,
                no_inverse = 0x800401ec, no_prefix = 0x800401ee, too_small = 0x8007000e;
constexpr Guid system_class(Dword number) { return guid(number,0,0,com_tail); }
constexpr Guid iid_moniker = system_class(0xf), iid_rot_data = guid(0xf29f6bc0,0x5021,0x11ce,0xaa1500006901293f),
               iid_enum = system_class(0x102), iid_container = system_class(0x11c), iid_parse = system_class(0x11a),
               iid_persist_file = system_class(0x10b), iid_factory = system_class(1), iid_storage = system_class(0xb);
// The slots of IMoniker and of the interfaces it works with.
enum Slot : unsigned { bind_object = 8, bind_storage, reduce, compose_with, enumerate, is_equal, hash, is_running, changed_at,
    inverse, common_prefix, relative_path, display_name, parse_name, system_kind };
enum : unsigned { get_options = 7, get_table = 8, table_running = 5, table_object = 6, table_time = 8 };

enum class Kind : unsigned { composite = 1, file, anti, item, pointer, none, clsid }; // MKSYS_*
struct Moniker {
    Kind kind{};
    String text{};               // the path or the item
    std::optional<String> delimiter{};
    Dword count{1};              // of an anti moniker
    Guid id{};                   // of a class moniker
    Bytes extra{};               // after it: UTF-16 with a terminator
    Va object{};                 // of a pointer moniker
    std::vector<Va> parts{};     // of a composite, none of them composites
};
struct Monikers { std::map<Va,std::shared_ptr<Moniker>> list; };
constexpr const char* key = "ole.monikers";

constexpr std::string_view methods[]{"class","dirty","load","save","size","bind","storage","reduce","compose","enumerate","equal","hash",
    "running","time","inverse","prefix","relative","name","parse","kind"};
constexpr std::string_view data_methods[]{"data"}, marshal_methods[]{"m.class","m.size","m.marshal","m.unmarshal","m.nothing","m.nothing"};
constexpr Guid agile = guid(0x94ea2b94,0xe9cc,0x49e0,0xc0ffee64ca8f5b90);
constexpr Guid file_ids[]{iid_moniker,iid_persist_stream,iid_persist,system_class(0x303),agile}, item_ids[]{iid_moniker,iid_persist_stream,iid_persist,system_class(0x304),agile},
    anti_ids[]{iid_moniker,iid_persist_stream,iid_persist,system_class(0x305),agile}, pointer_ids[]{iid_moniker,iid_persist_stream,iid_persist,system_class(0x306),agile},
    composite_ids[]{iid_moniker,iid_persist_stream,iid_persist,system_class(0x309),agile}, class_ids[]{iid_moniker,iid_persist_stream,iid_persist,system_class(0x31a),agile},
    data_ids[]{iid_rot_data}, marshal_ids[]{system_class(3)};
constexpr Interface file_faces[]{{file_ids,methods},{marshal_ids,marshal_methods},{data_ids,data_methods}}, item_faces[]{{item_ids,methods},{marshal_ids,marshal_methods},{data_ids,data_methods}},
    anti_faces[]{{anti_ids,methods},{marshal_ids,marshal_methods},{data_ids,data_methods}}, pointer_faces[]{{pointer_ids,methods},{marshal_ids,marshal_methods}},
    composite_faces[]{{composite_ids,methods},{marshal_ids,marshal_methods},{data_ids,data_methods}}, class_faces[]{{class_ids,methods},{marshal_ids,marshal_methods},{data_ids,data_methods}};
void destroy(Context& x, Va block) {
    const auto it = CoreOps::with_state<Monikers>(x,key,[&](Monikers& s) {
        auto node = s.list.extract(block);
        return node.mapped();
    });
    com_release(x,it->object);
    for (const auto part : it->parts) com_release(x,part);
}
constexpr Class file_class{P,file_faces,destroy}, item_class{P,item_faces,destroy}, anti_class{P,anti_faces,destroy},
    pointer_class{P,pointer_faces,destroy}, composite_class{P,composite_faces,destroy}, class_class{P,class_faces,destroy};
const Class& class_of(Kind kind) {
    switch (kind) {
    case Kind::file: return file_class;
    case Kind::item: return item_class;
    case Kind::anti: return anti_class;
    case Kind::pointer: return pointer_class;
    case Kind::composite: return composite_class;
    default: return class_class;
    }
}
constexpr std::pair<Kind,Dword> class_numbers[]{{Kind::file,0x303},{Kind::item,0x304},{Kind::anti,0x305},{Kind::pointer,0x306},{Kind::composite,0x309},{Kind::clsid,0x31a}};

std::shared_ptr<Moniker> at_block(Context& x, Va block) {
    return CoreOps::with_state<Monikers>(x,key,[&](Monikers& s) { return s.list.at(block); });
}
std::shared_ptr<Moniker> own(Context& x) { return at_block(x,self(x)); }
// The host's view of a moniker that is one of these; null for any other.
std::shared_ptr<Moniker> known(Context& x, Va object) {
    for (const auto& [kind,number] : class_numbers) if (is(x,object,class_of(kind))) return at_block(x,block_of(x,object));
    return nullptr;
}
Va make(Context& x, Moniker value) { // one reference
    const auto block = create(x,class_of(value.kind));
    if (!block) return 0;
    CoreOps::with_state<Monikers>(x,key,[&](Monikers& s) { return s.list[block] = std::make_shared<Moniker>(std::move(value)), 0; });
    return face(block);
}
Dword give(Context& x, Va out, Moniker value) {
    const auto object = make(x,std::move(value));
    x.m.write(out,object);
    return object ? ok : no_memory;
}
Va anti(Context& x, Dword count) { Moniker it{Kind::anti}; it.count = count; return make(x,std::move(it)); }

String upper(View text) {
    String out(text);
    for (auto& ch : out) ch = char16_t(Text::change_case(ch,true));
    return out;
}
Dword hash_of(View text) {
    Dword out = 0;
    for (const auto ch : upper(text)) out = out*3 ^ ch;
    return out;
}
String guid_text(const Guid& id) {
    static constexpr char16_t digits[] = u"0123456789ABCDEF";
    String out;
    for (const int i : {3,2,1,0,-1,5,4,-1,7,6,-1,8,9,-1,10,11,12,13,14,15}) {
        if (i < 0) { out += u'-'; continue; }
        out += digits[id[i] >> 4];
        out += digits[id[i] & 15];
    }
    return out;
}

// ---- Composition -----------------------------------------------------------

std::vector<Va> parts_of(Context& x, Va object) { // borrowed
    if (!object) return {};
    const auto it = known(x,object);
    if (it && it->kind == Kind::composite) return it->parts;
    return {object};
}
// Takes over the references in `parts`.
Va join(Context& x, std::vector<Va> parts) {
    if (parts.empty()) return 0;
    if (parts.size() == 1) return parts[0];
    Moniker it{Kind::composite};
    it.parts = std::move(parts);
    return make(x,std::move(it));
}
// Left followed by right. Neighbours that combine without a composite do so:
// an anti moniker takes away what is before it.
Dword compose(Context& x, Va left, Va right, Va& out) {
    out = 0;
    auto a = parts_of(x,left), b = parts_of(x,right);
    for (const auto part : a) com_add_ref(x,part);
    for (const auto part : b) com_add_ref(x,part);
    Local local(x);
    const auto slot = local.room(8);
    while (!a.empty() && !b.empty()) {
        x.m.write<Va>(slot,0);
        const auto hr = call(x,a.back(),compose_with,b.front(),1,slot);
        if (bad(hr)) {
            if (hr == need_generic) break;
            for (const auto part : a) com_release(x,part);
            for (const auto part : b) com_release(x,part);
            return hr;
        }
        com_release(x,a.back());
        com_release(x,b.front());
        a.pop_back();
        b.erase(b.begin());
        if (const auto both = x.m.read<Va>(slot)) b.insert(b.begin(),both);
    }
    a.insert(a.end(),b.begin(),b.end());
    const bool any = !a.empty();
    out = join(x,std::move(a));
    return out || !any ? ok : no_memory;
}
// A composite without its last part; with one reference, or null.
Va all_but_last(Context& x, const Moniker& it) {
    std::vector<Va> rest(it.parts.begin(),it.parts.end()-1);
    for (const auto part : rest) com_add_ref(x,part);
    return join(x,std::move(rest));
}

bool absolute(View path) { return path.starts_with(u"\\") || path.starts_with(u"/") || (path.size() > 1 && path[1] == u':'); }
std::vector<String> pieces(View path) {
    std::vector<String> out;
    for (std::size_t at = 0; at <= path.size();) {
        auto end = path.find_first_of(u"\\/",at);
        if (end == View::npos) end = path.size();
        out.emplace_back(path.substr(at,end-at));
        at = end+1;
    }
    return out;
}
String joined(std::span<const String> parts) {
    String out;
    for (std::size_t i = 0; i < parts.size(); ++i) out += (i ? u"\\" : u"") + parts[i];
    return out;
}

Va compose_method(Context& x) { // ComposeWith(right, only if not generic, out**)
    const auto right = x.arg(1), out = x.arg(3);
    if (!out) return invalid;
    x.m.write<Va>(out,0);
    const auto it = own(x);
    const bool only = x.arg32(2);
    if (!right) {
        if (it->kind != Kind::composite) return invalid;
        if (only) return need_generic;
        com_add_ref(x,x.arg(0));
        x.m.write(out,x.arg(0));
        return ok;
    }
    const auto other = known(x,right);
    if (other && it->kind != Kind::composite && it->kind != Kind::anti) {
        if (other->kind == Kind::anti) {
            const auto left = it->kind == Kind::clsid || other->count <= 1 ? 0 : other->count-1;
            if (!left) return ok;
            const auto rest = anti(x,left);
            x.m.write(out,rest);
            return rest ? ok : no_memory;
        }
        if (it->kind == Kind::file && other->kind == Kind::file) {
            if (absolute(other->text)) return bad_syntax;
            auto parts = pieces(it->text);
            const auto more = pieces(other->text);
            std::size_t at = 0;
            for (; at < more.size() && (more[at] == u".." || more[at] == u"."); ++at)
                if (more[at] == u"..") {
                    if (parts.empty()) return bad_syntax;
                    parts.pop_back();
                }
            parts.insert(parts.end(),more.begin()+long(at),more.end());
            Moniker both{Kind::file};
            both.text = joined(parts);
            return give(x,out,std::move(both));
        }
    }
    if (only) return need_generic;
    Va both{};
    const auto hr = compose(x,x.arg(0),right,both);
    x.m.write(out,both);
    return hr;
}

// ---- Bind contexts ---------------------------------------------------------

Va table_of(Context& x, Va context) { // one reference
    Local local(x);
    const auto out = local.room(8);
    x.m.write<Va>(out,0);
    return bad(call(x,context,get_table,out)) ? 0 : x.m.read<Va>(out);
}
struct Options { Dword size{16}, flags{}, mode{2}, deadline{}; };
Options options_of(Context& x, Va context) {
    Local local(x);
    const auto at = local.value(Options{});
    return bad(call(x,context,get_options,at)) ? Options{} : x.m.read<Options>(at);
}
// BINDSPEED_*: how long a container may take.
Dword speed_of(Context& x, Va context) {
    const auto deadline = options_of(x,context).deadline;
    return !deadline ? 1 : deadline < 2500 ? 3 : 2;
}
// The running object a moniker names; one reference, or null.
Va running_object(Context& x, Va context, Va moniker) {
    const auto table = table_of(x,context);
    if (!table) return 0;
    Local local(x);
    const auto out = local.room(8);
    x.m.write<Va>(out,0);
    const auto hr = call(x,table,table_object,moniker,out);
    com_release(x,table);
    return hr == ok ? x.m.read<Va>(out) : 0;
}
Dword running(Context& x, Va context, Va moniker) {
    const auto table = table_of(x,context);
    if (!table) return failed;
    const auto hr = call(x,table,table_running,moniker);
    com_release(x,table);
    return hr;
}
Dword bind_to(Context& x, Va moniker, Va context, Va left, const Guid& id, Va& out, unsigned slot = bind_object) {
    Local local(x);
    const auto place = local.room(8);
    x.m.write<Va>(place,0);
    const auto hr = call(x,moniker,slot,context,left,local.value(id),place);
    out = bad(hr) ? 0 : x.m.read<Va>(place);
    return hr;
}

std::optional<String> registry(Context& x, const String& path) {
    Local local(x);
    const auto out = local.room(1040);
    x.m.write<Dword>(out,1024);
    if (CoreOps::invoke(x,"advapi32.dll","RegGetValueW",{0x80000000,local.text(path),0,6,0,out+8,out})) return std::nullopt;
    return x.c.wide(out+8);
}

// GetClassFile: the class a storage names, or that of the extension.
Dword file_class_id(Context& x, const String& path, Guid& id) {
    Local local(x);
    const auto name = local.text(path);
    if (Dword(CoreOps::invoke(x,K,"GetFileAttributesW",{name})) == 0xffffffff) return cannot_open;
    const auto out = local.room(32);
    if (Dword(CoreOps::invoke(x,O,"StgIsStorageFile",{name})) == ok) {
        x.m.write<Va>(out,0);
        if (!bad(Dword(CoreOps::invoke(x,O,"StgOpenStorage",{name,0,0x20,0,0,out})))) {
            const auto storage = x.m.read<Va>(out);
            const auto hr = Dword(CoreOps::invoke(x,O,"ReadClassStg",{storage,out+16}));
            com_release(x,storage);
            if (!bad(hr) && x.m.read<Guid>(out+16) != Guid{}) { id = x.m.read<Guid>(out+16); return ok; }
        }
    }
    const auto dot = path.find_last_of(u".\\/:");
    if (dot == String::npos || path[dot] != u'.') return no_extension;
    const auto program = registry(x,path.substr(dot));
    if (!program) return no_extension;
    if (bad(Dword(CoreOps::invoke(x,O,"CLSIDFromProgID",{local.text(*program),out})))) return no_extension;
    id = x.m.read<Guid>(out);
    return ok;
}

Dword bind_file(Context& x, const Moniker& it, Va context, Va left, const Guid& id, Va& out) {
    if (!left) if (const auto object = running_object(x,context,x.arg(0))) {
        const auto hr = com_query(x,object,id,out);
        com_release(x,object);
        return hr;
    }
    Local local(x);
    Va file{};
    Dword hr;
    if (left) {
        Va factory{};
        if (bad(hr = bind_to(x,left,context,0,iid_factory,factory))) return hr;
        const auto place = local.room(8);
        x.m.write<Va>(place,0);
        hr = call(x,factory,3,0,local.value(iid_persist_file),place); // IClassFactory::CreateInstance
        com_release(x,factory);
        if (bad(hr)) return hr;
        file = x.m.read<Va>(place);
    } else {
        Guid type;
        if (bad(hr = file_class_id(x,it.text,type))) return hr;
        const auto place = local.room(8);
        x.m.write<Va>(place,0);
        hr = Dword(CoreOps::invoke(x,O,"CoCreateInstance",{local.value(type),0,0x15,local.value(iid_persist_file),place}));
        if (bad(hr)) return hr;
        file = x.m.read<Va>(place);
    }
    hr = call(x,file,5,local.text(it.text),options_of(x,context).mode); // IPersistFile::Load
    if (!bad(hr)) hr = com_query(x,file,id,out);
    com_release(x,file);
    return hr;
}

// What an item's container answers: GetObject, GetObjectStorage or IsRunning.
Dword bind_item(Context& x, const Moniker& it, Va context, Va left, bool storage, const Guid& id, Va& out) {
    if (!left) return invalid;
    Va container{};
    if (const auto hr = bind_to(x,left,context,0,iid_container,container); bad(hr)) return hr;
    Local local(x);
    const auto name = local.text(it.text), type = local.value(id), place = local.room(8);
    x.m.write<Va>(place,0);
    const auto hr = storage ? call(x,container,7,name,context,type,place) : call(x,container,6,name,speed_of(x,context),context,type,place);
    com_release(x,container);
    out = bad(hr) ? 0 : x.m.read<Va>(place);
    return hr;
}

Va bind_method(Context& x) { // BindToObject and BindToStorage(context, left, iid, out**)
    const bool storage = x.name == "storage";
    const auto context = x.arg(1), left = x.arg(2);
    if (!x.arg(3) || !x.arg(4)) return bad_pointer;
    x.m.write<Va>(x.arg(4),0);
    const auto it = own(x);
    const auto id = x.m.read<Guid>(x.arg(3));
    Va out{};
    Dword hr = invalid;
    if (!context && it->kind != Kind::pointer) return invalid;
    switch (it->kind) {
    case Kind::file:
        if (!storage) { hr = bind_file(x,*it,context,left,id,out); break; }
        if (id == iid_storage) {
            Local local(x);
            const auto place = local.room(8);
            x.m.write<Va>(place,0);
            hr = Dword(CoreOps::invoke(x,O,"StgOpenStorage",{local.text(it->text),0,options_of(x,context).mode,0,0,place}));
            if (!bad(hr)) out = x.m.read<Va>(place);
        } else if (id == system_class(0xc)) { // IStream
            Local local(x);
            const auto place = local.room(8);
            x.m.write<Va>(place,0);
            hr = Dword(CoreOps::invoke(x,"shlwapi.dll","SHCreateStreamOnFileEx",{local.text(it->text),options_of(x,context).mode,0,0,0,place}));
            if (!bad(hr)) out = x.m.read<Va>(place);
        } else hr = id == system_class(0xa) ? unexpected : no_interface;
        break;
    case Kind::item: hr = bind_item(x,*it,context,left,storage,id,out); break;
    case Kind::pointer: hr = it->object ? com_query(x,it->object,id,out) : unexpected; break;
    case Kind::clsid: {
        Local local(x);
        const auto options = options_of(x,context);
        const auto place = local.room(8);
        (void)options;
        x.m.write<Va>(place,0);
        hr = Dword(CoreOps::invoke(x,O,"CoGetClassObject",{local.value(it->id),0x15,0,local.value(id),place}));
        if (!bad(hr)) out = x.m.read<Va>(place);
        break;
    }
    case Kind::composite: {
        if (it->parts.empty()) return invalid;
        if (!left && !storage) if (const auto object = running_object(x,context,x.arg(0))) {
            hr = com_query(x,object,id,out);
            com_release(x,object);
            break;
        }
        const auto rest = all_but_last(x,*it);
        Va before{};
        hr = compose(x,left,rest,before);
        com_release(x,rest);
        if (!bad(hr)) hr = bind_to(x,it->parts.back(),context,before,id,out,storage ? bind_storage : bind_object);
        com_release(x,before);
        break;
    }
    default: return not_implemented;
    }
    if (!bad(hr)) x.m.write(x.arg(4),out);
    return hr;
}

Va running_method(Context& x) { // IsRunning(context, left, newly running)
    const auto context = x.arg(1), left = x.arg(2), newly = x.arg(3);
    const auto it = own(x);
    if (it->kind == Kind::pointer) return ok;
    if (it->kind == Kind::clsid) return not_implemented;
    if (!context) return invalid;
    if (it->kind == Kind::anti) return no;
    if (it->kind == Kind::item && left) {
        if (const auto hr = call(x,left,is_running,context,0,0); hr != ok) return hr;
        Va container{};
        if (const auto hr = bind_to(x,left,context,0,iid_container,container); bad(hr)) return hr;
        Local local(x);
        const auto hr = call(x,container,8,local.text(it->text));
        com_release(x,container);
        return hr;
    }
    if (newly) return call(x,newly,is_equal,x.arg(0)) == ok ? ok : no;
    if (it->kind != Kind::composite) return running(x,context,x.arg(0)) == ok ? ok : no;
    if (it->parts.empty()) return invalid;
    if (!left && running(x,context,x.arg(0)) == ok) return ok;
    const auto rest = all_but_last(x,*it);
    Va before{};
    auto hr = compose(x,left,rest,before);
    com_release(x,rest);
    if (!bad(hr)) hr = call(x,it->parts.back(),is_running,context,before,0);
    com_release(x,before);
    return hr;
}

Va time_method(Context& x) { // GetTimeOfLastChange(context, left, FILETIME*)
    const auto context = x.arg(1), left = x.arg(2), out = x.arg(3);
    const auto it = own(x);
    if (it->kind == Kind::anti || it->kind == Kind::pointer) return not_implemented;
    if (it->kind == Kind::clsid) return unavailable;
    if (!context || !out) return invalid;
    const auto from_table = [&](Va moniker) {
        const auto table = table_of(x,context);
        if (!table) return failed;
        const auto hr = call(x,table,table_time,moniker,out);
        com_release(x,table);
        return hr;
    };
    if (it->kind == Kind::file) {
        if (from_table(x.arg(0)) == ok) return ok;
        Local local(x);
        const auto data = local.room(40);
        if (!CoreOps::invoke(x,K,"GetFileAttributesExW",{local.text(it->text),0,data})) return Dword{0x800401e5}; // MK_E_NOOBJECT
        x.m.write(out,x.m.read<std::array<Dword,2>>(data+20));
        return ok;
    }
    if (it->kind == Kind::item && !left) return not_bindable;
    if (it->kind == Kind::composite && it->parts.empty()) return invalid;
    Va whole{};
    auto hr = compose(x,left,x.arg(0),whole);
    if (bad(hr)) return hr;
    hr = from_table(whole);
    com_release(x,whole);
    if (hr == ok) return ok;
    if (it->kind == Kind::item) return call(x,left,changed_at,context,0,out);
    const auto rest = all_but_last(x,*it);
    Va before{};
    hr = compose(x,left,rest,before);
    com_release(x,rest);
    if (!bad(hr)) hr = call(x,it->parts.back(),changed_at,context,before,out);
    com_release(x,before);
    return hr;
}

Va inverse_method(Context& x) {
    const auto out = x.arg(1);
    if (!out) return invalid;
    x.m.write<Va>(out,0);
    const auto it = own(x);
    if (it->kind == Kind::anti) return no_inverse;
    if (it->kind != Kind::composite) {
        const auto object = anti(x,1);
        x.m.write(out,object);
        return object ? ok : no_memory;
    }
    if (it->parts.empty()) return invalid;
    Local local(x);
    const auto place = local.room(8);
    Va all{};
    for (auto part = it->parts.rbegin(); part != it->parts.rend(); ++part) {
        x.m.write<Va>(place,0);
        auto hr = call(x,*part,inverse,place);
        const auto next = bad(hr) ? 0 : x.m.read<Va>(place);
        Va both{};
        if (!bad(hr)) hr = compose(x,all,next,both);
        com_release(x,next);
        com_release(x,all);
        if (bad(hr)) return hr;
        all = both;
    }
    x.m.write(out,all);
    return ok;
}

// ---- Comparing -------------------------------------------------------------

bool equal(Context& x, Va a, Va b) { return a == b || call(x,a,is_equal,b) == ok; }

Va equal_method(Context& x) {
    if (!x.arg(1)) return invalid;
    const auto a = own(x), b = known(x,x.arg(1));
    if (!b || a->kind != b->kind) return no;
    switch (a->kind) {
    case Kind::file: case Kind::item: return service::same(a->text,b->text) ? ok : no;
    case Kind::anti: return a->count == b->count ? ok : no;
    case Kind::clsid: return a->id == b->id ? ok : no;
    case Kind::pointer: {
        if (!a->object || !b->object) return a->object == b->object ? ok : no;
        Va first{}, second{};
        com_query(x,a->object,iid_unknown,first);
        com_query(x,b->object,iid_unknown,second);
        com_release(x,first);
        com_release(x,second);
        return first == second ? ok : no;
    }
    default:
        if (a->parts.size() != b->parts.size()) return no;
        for (std::size_t i = 0; i < a->parts.size(); ++i) if (!equal(x,a->parts[i],b->parts[i])) return no;
        return ok;
    }
}

Va hash_method(Context& x) {
    if (!x.arg(1)) return bad_pointer;
    const auto it = own(x);
    Dword value = 0;
    switch (it->kind) {
    case Kind::file: case Kind::item: value = hash_of(it->text); break;
    case Kind::anti: value = 0x80000000 | it->count; break;
    case Kind::clsid: std::memcpy(&value,it->id.data(),4); break;
    case Kind::pointer: value = Dword(it->object); break;
    default: {
        if (it->parts.empty()) return unexpected;
        Local local(x);
        const auto one = local.room(8);
        for (const auto part : it->parts) {
            if (const auto hr = call(x,part,hash,one); bad(hr)) return hr;
            value ^= x.m.read<Dword>(one);
        }
    }
    }
    x.m.write(x.arg(1),value);
    return ok;
}

// The part two paths share, by whole names.
std::optional<String> shared_path(const String& a, const String& b) {
    const auto first = pieces(a), second = pieces(b);
    std::size_t same = 0;
    while (same < first.size() && same < second.size() && service::same(first[same],second[same])) ++same;
    if (!same || (same == 1 && first[0].empty())) return std::nullopt;
    auto out = joined(std::span(first).first(same));
    if (same == 1 && out.ends_with(u':')) out += u'\\';
    return out;
}

// MonikerCommonPrefixWith for two lists of parts.
Dword shared_parts(Context& x, Va left, Va right, Va out) {
    const auto a = parts_of(x,left), b = parts_of(x,right);
    if (a.empty() || b.empty() || (a.size() == 1 && b.size() == 1)) return no_prefix;
    std::size_t same = 0;
    while (same < a.size() && same < b.size() && equal(x,a[same],b[same])) ++same;
    if (!same) {
        if (a.size() > 1 && b.size() > 1) return ok; // nothing, which is not an error here
        const auto first = known(x,a[0]), second = known(x,b[0]);
        if (first && second && first->kind == Kind::file && second->kind == Kind::file)
            if (const auto path = shared_path(first->text,second->text)) {
                Moniker it{Kind::file};
                it.text = *path;
                return give(x,out,std::move(it));
            }
        return no_prefix;
    }
    std::vector<Va> prefix(a.begin(),a.begin()+long(same));
    if (same == b.size() && same < a.size()) prefix = b;
    for (const auto part : prefix) com_add_ref(x,part);
    const auto object = join(x,std::move(prefix));
    x.m.write(out,object);
    if (!object) return no_memory;
    return same == a.size() && same == b.size() ? is_us : same == a.size() ? is_me : same == b.size() ? is_him : ok;
}

Va prefix_method(Context& x) { // CommonPrefixWith(other, out**)
    const auto other = x.arg(1), out = x.arg(2);
    if (!out) return invalid;
    x.m.write<Va>(out,0);
    if (!other) return invalid;
    const auto a = own(x), b = known(x,other);
    const auto answer = [&](Va object, Dword hr) { com_add_ref(x,object); x.m.write(out,object); return hr; };
    if (a->kind == Kind::composite || !b || b->kind == Kind::composite) return shared_parts(x,x.arg(0),other,out);
    if (a->kind == Kind::anti && b->kind == Kind::anti)
        return a->count == b->count ? answer(x.arg(0),is_us) : a->count < b->count ? answer(x.arg(0),is_me) : answer(other,is_him);
    if (equal(x,x.arg(0),other)) return answer(x.arg(0),is_us);
    if (a->kind == Kind::file && b->kind == Kind::file)
        if (const auto path = shared_path(a->text,b->text)) {
            if (service::same(*path,a->text)) return answer(x.arg(0),is_me);
            if (service::same(*path,b->text)) return answer(other,is_him);
            Moniker it{Kind::file};
            it.text = *path;
            return give(x,out,std::move(it));
        }
    return no_prefix;
}

// The moniker that leads from `from` to `to`.
Dword relative(Context& x, Va from, Va to, Va out) {
    const auto a = parts_of(x,from), b = parts_of(x,to);
    std::size_t same = 0;
    while (same < a.size() && same < b.size() && equal(x,a[same],b[same])) ++same;
    const auto whole = [&] { com_add_ref(x,to); x.m.write(out,to); return is_him; };
    if (!same) return whole();
    Local local(x);
    const auto place = local.room(8);
    Va back{};
    for (std::size_t i = a.size(); i-- > same;) {
        x.m.write<Va>(place,0);
        if (bad(call(x,a[i],inverse,place))) { com_release(x,back); return whole(); }
        const auto next = x.m.read<Va>(place);
        Va both{};
        const auto hr = compose(x,back,next,both);
        com_release(x,back);
        com_release(x,next);
        if (bad(hr)) return hr;
        back = both;
    }
    std::vector<Va> rest(b.begin()+long(same),b.end());
    for (const auto part : rest) com_add_ref(x,part);
    const auto ahead = join(x,std::move(rest));
    Va both{};
    const auto hr = compose(x,back,ahead,both);
    com_release(x,back);
    com_release(x,ahead);
    x.m.write(out,both);
    return hr;
}

Va relative_method(Context& x) { // RelativePathTo(other, out**)
    const auto other = x.arg(1), out = x.arg(2);
    if (!out) return invalid;
    x.m.write<Va>(out,0);
    if (!other) return invalid;
    const auto a = own(x), b = known(x,other);
    switch (a->kind) {
    case Kind::pointer: return not_implemented;
    case Kind::item: return not_bindable;
    case Kind::file: {
        if (!b || b->kind != Kind::file) break;
        const auto first = pieces(a->text), second = pieces(b->text);
        std::size_t same = 0;
        while (same < first.size() && same < second.size() && service::same(first[same],second[same])) ++same;
        if (!same) break;
        std::vector<String> parts(first.size()-same,u"..");
        parts.insert(parts.end(),second.begin()+long(same),second.end());
        Moniker it{Kind::file};
        it.text = joined(parts);
        return give(x,out,std::move(it));
    }
    case Kind::composite: return relative(x,x.arg(0),other,out);
    default: break;
    }
    com_add_ref(x,other);
    x.m.write(out,other);
    return is_him;
}

// ---- Names and streams -----------------------------------------------------

String name_of(const Moniker& it) {
    switch (it.kind) {
    case Kind::file: return it.text;
    case Kind::item: return it.delimiter.value_or(u"")+it.text;
    case Kind::anti: {
        String out;
        for (Dword i = 0; i < it.count; ++i) out += u"\\..";
        return out;
    }
    default: {
        String extra(it.extra.size()/2,0);
        if (!it.extra.empty()) std::memcpy(extra.data(),it.extra.data(),extra.size()*2);
        return u"clsid:"+guid_text(it.id)+extra.substr(0,extra.find(u'\0'))+u":";
    }
    }
}

Va name_method(Context& x) { // GetDisplayName(context, left, out**)
    if (!x.arg(3)) return invalid;
    x.m.write<Va>(x.arg(3),0);
    const auto it = own(x);
    if (!x.arg(1)) return invalid;
    if (it->kind == Kind::pointer) return not_implemented;
    String text;
    if (it->kind == Kind::composite) {
        if (it->parts.empty()) return invalid;
        Local local(x);
        const auto place = local.room(8);
        for (const auto part : it->parts) {
            x.m.write<Va>(place,0);
            if (const auto hr = call(x,part,display_name,x.arg(1),0,place); bad(hr)) return hr;
            const auto one = x.m.read<Va>(place);
            if (one) text += x.c.wide(one);
            task_free(x,one);
        }
    } else text = name_of(*it);
    const auto out = task_string(x,text);
    x.m.write(x.arg(3),out);
    return out ? ok : no_memory;
}

template <class T> void append(Bytes& out, const T& value) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(),bytes,bytes+sizeof(T));
}
void append(Bytes& out, View text) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(text.data());
    out.insert(out.end(),bytes,bytes+text.size()*2);
}
bool plain(View text) { return std::ranges::all_of(text,[](char16_t ch) { return ch < 0x80; }); }
// The two strings of an item moniker: a count, ANSI with a terminator and,
// when that loses something, UTF-16 without one.
void append_item(Bytes& out, const std::optional<String>& text) {
    if (!text) return append(out,Dword{0});
    auto bytes = service::encoded(*text,false);
    if (!plain(*text)) append(bytes,View(*text));
    append(out,Dword(bytes.size()));
    out.insert(out.end(),bytes.begin(),bytes.end());
}

Bytes stream_form(const Moniker& it) {
    Bytes out;
    switch (it.kind) {
    case Kind::item:
        append_item(out,it.delimiter);
        append_item(out,it.text);
        break;
    case Kind::anti: append(out,it.count); break;
    case Kind::clsid:
        append(out,it.id);
        append(out,Dword(it.extra.size()));
        out.insert(out.end(),it.extra.begin(),it.extra.end());
        break;
    case Kind::file: {
        View path = it.text;
        std::uint16_t up = 0;
        while (path.starts_with(u"..\\")) { path.remove_prefix(3); ++up; }
        const auto bytes = service::encoded(path,false);
        // The length of the \\server\share part, or none.
        std::uint16_t server = 0xffff;
        if (path.starts_with(u"\\\\")) {
            const auto share = path.find(u'\\',2);
            const auto end = share == View::npos ? share : path.find(u'\\',share+1);
            server = std::uint16_t(end == View::npos ? path.size() : end);
        }
        append(out,up);
        append(out,Dword(bytes.size()));
        out.insert(out.end(),bytes.begin(),bytes.end());
        append(out,server);
        append(out,std::uint16_t{0xdead});
        append(out,std::array<std::uint8_t,20>{});
        if (plain(path)) append(out,Dword{0});
        else {
            append(out,Dword(path.size()*2+6));
            append(out,Dword(path.size()*2));
            append(out,std::uint16_t{3});
            append(out,path);
        }
        break;
    }
    default: break;
    }
    return out;
}

template <class T> Dword take(Context& x, Va stream, T& value) {
    Bytes data;
    const auto hr = read_stream(x,stream,sizeof(T),data);
    if (bad(hr)) return hr;
    if (data.size() != sizeof(T)) return failed;
    std::memcpy(&value,data.data(),sizeof(T));
    return ok;
}
Dword take_bytes(Context& x, Va stream, Dword count, Bytes& data) {
    if (count > (1u << 20)) return failed;
    const auto hr = read_stream(x,stream,count,data);
    return bad(hr) ? hr : data.size() == count ? ok : failed;
}

Dword load(Context& x, Moniker& it, Va stream) {
    Dword hr = ok, count = 0;
    Bytes data;
    switch (it.kind) {
    case Kind::anti:
        if ((hr = take(x,stream,count))) return hr;
        if (count > 0xfffff) return invalid;
        it.count = count;
        return ok;
    case Kind::clsid: {
        Guid id;
        if ((hr = take(x,stream,id)) || (hr = take(x,stream,count)) || (hr = take_bytes(x,stream,count,data))) return hr;
        it.id = id;
        it.extra = std::move(data);
        return ok;
    }
    case Kind::item:
        for (const bool item : {false,true}) {
            data.clear();
            if ((hr = take(x,stream,count)) || (hr = take_bytes(x,stream,count,data))) return hr;
            std::optional<String> text;
            if (count) {
                const auto end = std::size_t(std::ranges::find(data,0)-data.begin());
                if (end+1 < data.size()) {
                    text.emplace((data.size()-end-1)/2,u'\0');
                    std::memcpy(text->data(),data.data()+end+1,text->size()*2);
                    text->resize(std::min(text->size(),text->find(u'\0')));
                } else text = service::widen({reinterpret_cast<const char*>(data.data()),end});
            }
            if (item) it.text = text.value_or(u"");
            else it.delimiter = text;
        }
        return ok;
    case Kind::file: {
        std::uint16_t up = 0, constants[2];
        std::array<std::uint8_t,20> reserved;
        if ((hr = take(x,stream,up)) || (hr = take(x,stream,count)) || (hr = take_bytes(x,stream,count,data)) ||
            (hr = take(x,stream,constants)) || (hr = take(x,stream,reserved)) || (hr = take(x,stream,count))) return hr;
        auto path = service::widen({reinterpret_cast<const char*>(data.data()),std::size_t(std::ranges::find(data,0)-data.begin())});
        if (count) {
            Dword bytes = 0;
            std::uint16_t type = 0;
            data.clear();
            if ((hr = take(x,stream,bytes)) || (hr = take(x,stream,type)) || (hr = take_bytes(x,stream,bytes,data))) return hr;
            path.assign(bytes/2,0);
            std::memcpy(path.data(),data.data(),path.size()*2);
        }
        it.text.clear();
        for (unsigned i = 0; i < up; ++i) it.text += u"..\\";
        it.text += path;
        return ok;
    }
    case Kind::composite: {
        if (!it.parts.empty()) return unexpected;
        if ((hr = take(x,stream,count))) return hr;
        if (count > 0xffff) return failed;
        std::vector<Va> parts;
        for (Dword i = 0; i < count && !bad(hr); ++i) {
            Guid id;
            if (bad(hr = take(x,stream,id))) break;
            Local local(x);
            const auto place = local.room(8);
            x.m.write<Va>(place,0);
            hr = Dword(CoreOps::invoke(x,O,"CoCreateInstance",{local.value(id),0,1,local.value(iid_moniker),place}));
            if (bad(hr)) break;
            parts.push_back(x.m.read<Va>(place));
            hr = call(x,parts.back(),5,stream); // IPersistStream::Load
        }
        if (bad(hr)) {
            for (const auto part : parts) com_release(x,part);
            return hr;
        }
        it.parts = std::move(parts);
        return ok;
    }
    default: return not_implemented;
    }
}

Va save_method(Context& x) {
    if (!x.arg(1)) return invalid;
    const auto it = own(x);
    if (it->kind == Kind::pointer) return not_implemented;
    if (it->kind != Kind::composite) return write_stream(x,x.arg(1),stream_form(*it));
    if (it->parts.empty()) return no_memory;
    Bytes head;
    append(head,Dword(it->parts.size()));
    if (const auto hr = write_stream(x,x.arg(1),head); bad(hr)) return hr;
    Local local(x);
    const auto id = local.room(16);
    for (const auto part : it->parts) {
        if (const auto hr = call(x,part,3,id); bad(hr)) return hr; // GetClassID
        const auto value = x.m.read<Guid>(id);
        if (const auto hr = write_stream(x,x.arg(1),value); bad(hr)) return hr;
        if (const auto hr = call(x,part,6,x.arg(1),x.arg(2)); bad(hr)) return hr;
    }
    return ok;
}

Va size_method(Context& x) {
    if (!x.arg(1)) return invalid;
    const auto it = own(x);
    Va size = 0;
    switch (it->kind) {
    case Kind::pointer: return not_implemented;
    case Kind::anti: size = 20; break;
    case Kind::clsid: size = 20+it->extra.size(); break;
    // Room for every character in both encodings, terminators and the class.
    case Kind::item: size = 26+4*(it->text.size()+1+(it->delimiter ? it->delimiter->size()+1 : 0)); break;
    case Kind::file: size = stream_form(*it).size()+it->text.size()*2; break;
    default: {
        if (it->parts.empty()) return invalid;
        Local local(x);
        const auto one = local.room(8);
        size = 20;
        for (const auto part : it->parts) {
            if (const auto hr = call(x,part,7,one); bad(hr)) return hr;
            size += x.m.read<Va>(one)+16;
        }
    }
    }
    x.m.write(x.arg(1),size);
    return ok;
}

// IROTData::GetComparisonData(buffer, room, count*)
Dword comparison(Context& x, Va object, Bytes& out) {
    const auto it = known(x,object);
    if (!it) {
        Va data{};
        if (const auto hr = com_query(x,object,iid_rot_data,data); bad(hr)) return hr;
        Local local(x);
        const auto buffer = local.room(4096), count = local.room(8);
        const auto hr = call(x,data,3,buffer,4096,count);
        com_release(x,data);
        if (bad(hr)) return hr;
        const auto at = out.size(), size = std::size_t{std::min(x.m.read<Dword>(count),4096u)};
        out.resize(at+size);
        x.m.read(buffer,out.data()+at,size);
        return ok;
    }
    for (const auto& [kind,number] : class_numbers) if (kind == it->kind) append(out,system_class(number));
    switch (it->kind) {
    case Kind::file: append(out,View(upper(it->text)+u'\0')); return ok;
    case Kind::item: append(out,View(upper(name_of(*it))+u'\0')); return ok;
    case Kind::anti: append(out,it->count); return ok;
    case Kind::clsid: append(out,it->id); return ok;
    case Kind::composite:
        if (it->parts.empty()) return unexpected;
        for (const auto part : it->parts) if (const auto hr = comparison(x,part,out); bad(hr)) return hr;
        return ok;
    default: return not_implemented;
    }
}
Va data_method(Context& x) {
    if (!x.arg(3)) return bad_pointer;
    x.m.write<Dword>(x.arg(3),0);
    Bytes data;
    if (const auto hr = comparison(x,face(self(x)),data); bad(hr)) return hr;
    if (data.size() > x.arg32(2)) return too_small;
    x.m.write(x.arg(1),data.data(),data.size());
    x.m.write(x.arg(3),Dword(data.size()));
    return ok;
}

// ---- Parsing ---------------------------------------------------------------

// Ask an object that parses names: ParseDisplayName(context, name, eaten*, out**)
Dword ask_parser(Context& x, Va parser, Va context, Va name, Va eaten, Va out) {
    return call(x,parser,3,context,name,eaten,out);
}
Va parse_method(Context& x) { // ParseDisplayName(context, left, name, eaten*, out**)
    const auto context = x.arg(1), left = x.arg(2), name = x.arg(3), eaten = x.arg(4), out = x.arg(5);
    const auto it = own(x);
    if (it->kind == Kind::anti) return not_implemented;
    if (!context || !name || !eaten || !out) return invalid;
    x.m.write<Va>(out,0);
    x.m.write<Dword>(eaten,0);
    Va parser{};
    Dword hr = bad_syntax;
    switch (it->kind) {
    case Kind::item:
        if (!left) return bad_syntax;
        hr = bind_item(x,*it,context,left,false,iid_parse,parser);
        break;
    case Kind::composite: {
        if (it->parts.empty()) return invalid;
        const auto rest = all_but_last(x,*it);
        Va before{};
        hr = compose(x,left,rest,before);
        com_release(x,rest);
        if (!bad(hr)) hr = call(x,it->parts.back(),parse_name,context,before,name,eaten,out);
        com_release(x,before);
        return hr;
    }
    case Kind::file: {
        // The class may parse without starting the program that owns the file.
        Guid type;
        Local local(x);
        if (!left && !bad(file_class_id(x,it->text,type))) {
            const auto place = local.room(8);
            x.m.write<Va>(place,0);
            if (!bad(Dword(CoreOps::invoke(x,O,"CoGetClassObject",{local.value(type),0x15,0,local.value(iid_parse),place})))) {
                parser = x.m.read<Va>(place);
                hr = ok;
                break;
            }
        }
        [[fallthrough]];
    }
    default: hr = bind_to(x,x.arg(0),context,left,iid_parse,parser);
    }
    if (bad(hr)) return hr;
    hr = ask_parser(x,parser,context,name,eaten,out);
    com_release(x,parser);
    return hr;
}

std::optional<Guid> read_guid(View text) {
    Guid out{};
    static constexpr int order[]{3,2,1,0,-1,5,4,-1,7,6,-1,8,9,-1,10,11,12,13,14,15};
    std::size_t at = 0;
    const auto digit = [](char16_t ch) { return ch >= u'0' && ch <= u'9' ? ch-u'0' : (ch | 32) >= u'a' && (ch | 32) <= u'f' ? (ch | 32)-u'a'+10 : -1; };
    for (const int i : order) {
        if (i < 0) { if (at >= text.size() || text[at++] != u'-') return std::nullopt; continue; }
        if (at+2 > text.size()) return std::nullopt;
        const int high = digit(text[at]), low = digit(text[at+1]);
        if (high < 0 || low < 0) return std::nullopt;
        out[std::size_t(i)] = std::uint8_t(high << 4 | low);
        at += 2;
    }
    return out;
}

// "clsid:" and an identifier, with whatever follows it up to a colon.
std::optional<std::pair<Moniker,Dword>> parse_class(View name) {
    if (name.size() < 42 || !service::same(name.substr(0,6),u"clsid:")) return std::nullopt;
    std::size_t at = 6;
    const bool braces = name[at] == u'{';
    at += braces;
    const auto id = read_guid(name.substr(at));
    if (!id) return std::nullopt;
    at += 36;
    if (braces && (at >= name.size() || name[at++] != u'}')) return std::nullopt;
    Moniker it{Kind::clsid};
    it.id = *id;
    const auto end = std::min(name.find(u':',at),name.size());
    if (end > at) append(it.extra,View(String(name.substr(at,end-at))+u'\0'));
    return std::pair{std::move(it),Dword(std::min(end+1,name.size()))};
}

Va parse_display_name(Context& x) { // MkParseDisplayName(context, name, eaten*, out**)
    const auto context = x.arg(0), eaten = x.arg(2), out = x.arg(3);
    if (!context || !x.arg(1) || !eaten || !out) return invalid;
    const auto name = x.c.wide(x.arg(1));
    if (name.empty()) return invalid;
    x.m.write<Dword>(eaten,0);
    x.m.write<Va>(out,0);
    Local local(x);
    const auto count = local.room(8), place = local.room(8);
    Va moniker{};
    Dword done = 0;
    if (auto parsed = parse_class(name)) {
        moniker = make(x,std::move(parsed->first));
        done = parsed->second;
    }
    // "ProgID:rest" and "@ProgID...": that class parses the whole name.
    if (!moniker) {
        const bool at = name[0] == u'@';
        auto end = at ? name.find_first_of(u"\\/:!",1) : name.find(u':');
        if (at && end == String::npos) end = name.size();
        if (end != String::npos && end > (at ? 1u : 1u)) {
            const auto id = local.room(16);
            const auto program = name.substr(at,end-at);
            if (!bad(Dword(CoreOps::invoke(x,O,"CLSIDFromProgID",{local.text(program),id})))) {
                x.m.write<Va>(place,0);
                auto hr = Dword(CoreOps::invoke(x,O,"CoGetClassObject",{id,0x15,0,local.value(iid_parse),place}));
                if (bad(hr)) hr = Dword(CoreOps::invoke(x,O,"CoCreateInstance",{id,0,0x15,local.value(iid_parse),place}));
                if (bad(hr)) return hr;
                const auto parser = x.m.read<Va>(place);
                x.m.write<Va>(place,0);
                hr = ask_parser(x,parser,context,x.arg(1),count,place);
                com_release(x,parser);
                if (bad(hr)) return hr;
                moniker = x.m.read<Va>(place);
                done = x.m.read<Dword>(count);
            }
        }
    }
    // The longest beginning that is a running file moniker or a file.
    for (auto length = name.size(); !moniker && length; ) {
        Moniker it{Kind::file};
        it.text = name.substr(0,length);
        const bool exists = Dword(CoreOps::invoke(x,K,"GetFileAttributesW",{local.text(it.text)})) != 0xffffffff;
        if (exists) {
            const auto buffer = local.room(2088);
            if (CoreOps::invoke(x,K,"GetFullPathNameW",{local.text(it.text),1024,buffer,0})) it.text = x.c.wide(buffer);
        }
        const auto candidate = make(x,std::move(it));
        if (candidate && (exists || running(x,context,candidate) == ok)) { moniker = candidate; done = Dword(length); break; }
        com_release(x,candidate);
        const auto end = length > 1 ? name.find_last_of(u"!\\/",length-1) : String::npos;
        length = end == String::npos ? 0 : end;
    }
    if (!moniker) return bad_syntax;
    // Each moniker parses what follows it.
    while (done < name.size()) {
        x.m.write<Va>(place,0);
        x.m.write<Dword>(count,0);
        const auto hr = call(x,moniker,parse_name,context,0,x.arg(1)+2*Va{done},count,place);
        const auto step = x.m.read<Dword>(count);
        if (bad(hr) || !step) {
            com_release(x,moniker);
            x.m.write(eaten,done);
            return bad(hr) ? hr : bad_syntax;
        }
        const auto next = x.m.read<Va>(place);
        Va both{};
        const auto joined = compose(x,moniker,next,both);
        com_release(x,moniker);
        com_release(x,next);
        if (bad(joined)) return joined;
        moniker = both;
        done += step;
    }
    x.m.write(eaten,done);
    x.m.write(out,moniker);
    return ok;
}

Dword bind_with(Context& x, Va moniker, Va options, Va id, Va out) {
    Local local(x);
    const auto place = local.room(8);
    auto hr = Dword(CoreOps::invoke(x,O,"CreateBindCtx",{0,place}));
    if (bad(hr)) return hr;
    const auto context = x.m.read<Va>(place);
    if (options) hr = call(x,context,6,options); // SetBindOptions
    if (!bad(hr)) hr = call(x,moniker,bind_object,context,0,id,out);
    com_release(x,context);
    return hr;
}

// ---- Enumeration of a composite's parts ------------------------------------

struct Walk { std::vector<Va> parts; std::size_t at{}; bool copies{}; };
struct Walks { std::map<Va,std::shared_ptr<Walk>> list; };
// An enumerator of a composite's parts cannot be copied; one of the running
// objects can.
constexpr std::string_view walk_methods[]{"e.next","e.skip","e.reset","e.clone"};
constexpr Guid walk_ids[]{iid_enum};
constexpr Interface walk_faces[]{{walk_ids,walk_methods}};
void destroy_walk(Context& x, Va block) {
    const auto it = CoreOps::with_state<Walks>(x,"ole.moniker.walks",[&](Walks& s) { return s.list.extract(block).mapped(); });
    for (const auto part : it->parts) com_release(x,part);
}
constexpr Class walk_class{P,walk_faces,destroy_walk};
std::shared_ptr<Walk> walk(Context& x) {
    const auto block = self(x);
    return CoreOps::with_state<Walks>(x,"ole.moniker.walks",[&](Walks& s) { return s.list.at(block); });
}
Dword walk_over(Context& x, Walk list, Va out) {
    const auto block = create(x,walk_class);
    if (!block) return no_memory;
    for (const auto part : list.parts) com_add_ref(x,part);
    CoreOps::with_state<Walks>(x,"ole.moniker.walks",[&](Walks& s) { return s.list[block] = std::make_shared<Walk>(std::move(list)), 0; });
    x.m.write(out,face(block));
    return ok;
}
Va enumerate_method(Context& x) { // Enum(forward, out**)
    const auto it = own(x);
    if (it->kind == Kind::pointer) return not_implemented;
    if (!x.arg(2)) return invalid;
    x.m.write<Va>(x.arg(2),0);
    if (it->kind != Kind::composite) return ok;
    if (it->parts.empty()) return invalid;
    Walk list{it->parts};
    if (!x.arg32(1)) std::ranges::reverse(list.parts);
    return walk_over(x,std::move(list),x.arg(2));
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::monikers() {
    static constexpr Entry table[]{
        {O,"CreateFileMoniker",[](Context& x) -> Va {
            if (!x.arg(1)) return invalid;
            x.m.write<Va>(x.arg(1),0);
            if (!x.arg(0)) return bad_syntax;
            Moniker it{Kind::file};
            it.text = x.c.wide(x.arg(0));
            return give(x,x.arg(1),std::move(it));
        }},
        {O,"CreateItemMoniker",[](Context& x) -> Va { // (delimiter, item, out**)
            if (!x.arg(2)) return invalid;
            Moniker it{Kind::item};
            if (x.arg(0)) it.delimiter = x.c.wide(x.arg(0));
            if (x.arg(1)) it.text = x.c.wide(x.arg(1));
            return give(x,x.arg(2),std::move(it));
        }},
        {O,"CreateAntiMoniker",[](Context& x) -> Va { return x.arg(0) ? give(x,x.arg(0),Moniker{Kind::anti}) : invalid; }},
        {O,"CreatePointerMoniker",[](Context& x) -> Va {
            if (!x.arg(1)) return invalid;
            Moniker it{Kind::pointer};
            it.object = x.arg(0);
            com_add_ref(x,it.object);
            return give(x,x.arg(1),std::move(it));
        }},
        {O,"CreateClassMoniker",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return invalid;
            Moniker it{Kind::clsid};
            it.id = x.m.read<Guid>(x.arg(0));
            return give(x,x.arg(1),std::move(it));
        }},
        {O,"CreateGenericComposite",[](Context& x) -> Va { // (first, rest, out**)
            if (!x.arg(2)) return bad_pointer;
            x.m.write<Va>(x.arg(2),0);
            Va both{};
            if (!x.arg(0) || !x.arg(1)) {
                both = x.arg(0) ? x.arg(0) : x.arg(1);
                com_add_ref(x,both);
            } else if (const auto hr = ::transmute::win64::compose(x,x.arg(0),x.arg(1),both); bad(hr)) return hr;
            x.m.write(x.arg(2),both);
            return ok;
        }},
        {O,"MkParseDisplayName",parse_display_name},
        {O,"MonikerCommonPrefixWith",[](Context& x) -> Va {
            if (!x.arg(2)) return invalid;
            x.m.write<Va>(x.arg(2),0);
            return shared_parts(x,x.arg(0),x.arg(1),x.arg(2));
        }},
        {O,"MonikerRelativePathTo",[](Context& x) -> Va { // (from, to, out**, TRUE)
            if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return invalid;
            x.m.write<Va>(x.arg(2),0);
            return relative(x,x.arg(0),x.arg(1),x.arg(2));
        }},
        {O,"BindMoniker",[](Context& x) -> Va { // (moniker, 0, iid, out**)
            if (!x.arg(0) || !x.arg(3)) return invalid;
            x.m.write<Va>(x.arg(3),0);
            return bind_with(x,x.arg(0),0,x.arg(2),x.arg(3));
        }},
        {O,"CoGetObject",[](Context& x) -> Va { // (name, BIND_OPTS*, iid, out**)
            if (!x.arg(0) || !x.arg(3)) return invalid;
            x.m.write<Va>(x.arg(3),0);
            Local local(x);
            const auto place = local.room(8), count = local.room(8), moniker = local.room(8);
            auto hr = Dword(CoreOps::invoke(x,O,"CreateBindCtx",{0,place}));
            if (bad(hr)) return hr;
            const auto context = x.m.read<Va>(place);
            hr = Dword(CoreOps::invoke(x,O,"MkParseDisplayName",{context,x.arg(0),count,moniker}));
            com_release(x,context);
            if (bad(hr)) return hr;
            const auto object = x.m.read<Va>(moniker);
            hr = bind_with(x,object,x.arg(1),x.arg(2),x.arg(3));
            com_release(x,object);
            return hr;
        }},
        {O,"GetClassFile",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return invalid;
            Guid id{};
            const auto hr = file_class_id(x,x.c.wide(x.arg(0)),id);
            x.m.write(x.arg(1),id);
            return hr;
        }},
        // For IRunningObjectTable::EnumRunning: (monikers, count, out**)
        {O,"COM.Moniker.Walk",[](Context& x) -> Va {
            Walk list{std::vector<Va>(x.arg32(1)),0,true};
            if (!list.parts.empty()) x.m.read(x.arg(0),list.parts.data(),8*list.parts.size());
            return walk_over(x,std::move(list),x.arg(2));
        }},
        // For CoCreateInstance: (first half of the IID, second half, out**, number of the class)
        {P,"new",[](Context& x) -> Va {
            for (const auto& [kind,number] : class_numbers) {
                if (number != x.arg32(3)) continue;
                Moniker it{kind};
                if (kind == Kind::item) it.delimiter = u"";
                const auto object = make(x,std::move(it));
                if (!object) return no_memory;
                Guid id;
                const std::array<Va,2> halves{x.arg(0),x.arg(1)};
                std::memcpy(id.data(),halves.data(),16);
                const auto hr = ole::query(x,block_of(x,object),id,x.arg(2));
                com_release(x,object);
                return hr;
            }
            return Dword{0x80040154};
        }},

        {P,"class",[](Context& x) -> Va {
            if (!x.arg(1)) return bad_pointer;
            const auto it = own(x);
            for (const auto& [kind,number] : class_numbers) if (kind == it->kind) x.m.write(x.arg(1),system_class(number));
            return ok;
        }},
        {P,"dirty",[](Context&) -> Va { return no; }},
        {P,"load",[](Context& x) -> Va { return x.arg(1) ? load(x,*own(x),x.arg(1)) : invalid; }},
        {P,"save",save_method},{P,"size",size_method},{P,"bind",bind_method},{P,"storage",bind_method},
        {P,"reduce",[](Context& x) -> Va { // (context, how far, left**, out**)
            const auto it = own(x);
            if (!x.arg(4) || (!x.arg(1) && (it->kind == Kind::file || it->kind == Kind::composite))) return invalid;
            com_add_ref(x,x.arg(0));
            x.m.write(x.arg(4),x.arg(0));
            return to_self;
        }},
        {P,"compose",compose_method},{P,"enumerate",enumerate_method},{P,"equal",equal_method},{P,"hash",hash_method},
        {P,"running",running_method},{P,"time",time_method},{P,"inverse",inverse_method},{P,"prefix",prefix_method},
        {P,"relative",relative_method},{P,"name",name_method},{P,"parse",parse_method},
        {P,"kind",[](Context& x) -> Va {
            if (!x.arg(1)) return invalid;
            x.m.write(x.arg(1),Dword(own(x)->kind));
            return ok;
        }},
        {P,"data",data_method},
        // Monikers travel by value: the class and what Save writes. A pointer
        // moniker takes its object along instead.
        {P,"m.class",[](Context& x) -> Va {
            if (!x.arg(6)) return invalid;
            const auto it = own(x);
            for (const auto& [kind,number] : class_numbers) if (kind == it->kind) x.m.write(x.arg(6),system_class(number));
            return ok;
        }},
        {P,"m.size",[](Context& x) -> Va {
            if (!x.arg(6)) return invalid;
            Local local(x);
            const auto it = own(x);
            if (it->kind == Kind::pointer)
                return Dword(CoreOps::invoke(x,O,"CoGetMarshalSizeMax",{x.arg(6),local.value(iid_unknown),it->object,x.arg(3),x.arg(4),x.arg(5)}));
            const auto size = local.room(8);
            const auto hr = call(x,face(self(x)),7,size);
            if (!bad(hr)) x.m.write(x.arg(6),x.m.read<Dword>(size));
            return hr;
        }},
        {P,"m.marshal",[](Context& x) -> Va {
            Local local(x);
            const auto it = own(x);
            if (it->kind == Kind::pointer)
                return Dword(CoreOps::invoke(x,O,"CoMarshalInterface",{x.arg(1),local.value(iid_unknown),it->object,x.arg(4),x.arg(5),x.arg(6)}));
            return call(x,face(self(x)),6,x.arg(1),0);
        }},
        {P,"m.unmarshal",[](Context& x) -> Va { // UnmarshalInterface(stream, iid, out**)
            if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return invalid;
            x.m.write<Va>(x.arg(3),0);
            const auto it = own(x);
            Dword hr = ok;
            if (it->kind == Kind::pointer) {
                Local local(x);
                const auto place = local.value(Va{0});
                hr = Dword(CoreOps::invoke(x,O,"CoUnmarshalInterface",{x.arg(1),local.value(iid_unknown),place}));
                if (!bad(hr)) com_release(x,std::exchange(it->object,x.m.read<Va>(place)));
            } else hr = load(x,*it,x.arg(1));
            return bad(hr) ? hr : ole::query(x,self(x),x.m.read<Guid>(x.arg(2)),x.arg(3));
        }},
        {P,"m.nothing",[](Context&) -> Va { return ok; }},

        {P,"e.next",[](Context& x) -> Va { // Next(count, out[], fetched*)
            const auto it = walk(x);
            if (!x.arg(2)) return invalid;
            const auto count = x.arg32(1);
            if (!count) x.m.write<Va>(x.arg(2),0);
            Dword got = 0;
            for (; got < count && it->at < it->parts.size(); ++got) {
                const auto part = it->parts[it->at++];
                com_add_ref(x,part);
                x.m.write(x.arg(2)+8*got,part);
            }
            if (x.arg(3)) x.m.write(x.arg(3),got);
            return got == count ? ok : no;
        }},
        {P,"e.skip",[](Context& x) -> Va {
            const auto it = walk(x);
            const auto left = it->parts.size()-it->at;
            it->at += std::min<std::size_t>(left,x.arg32(1));
            return x.arg32(1) <= left ? ok : no;
        }},
        {P,"e.reset",[](Context& x) -> Va { walk(x)->at = 0; return ok; }},
        {P,"e.clone",[](Context& x) -> Va {
            if (!x.arg(1)) return invalid;
            x.m.write<Va>(x.arg(1),0);
            const auto it = walk(x);
            return it->copies ? walk_over(x,*it,x.arg(1)) : not_implemented;
        }},
    };
    return table;
}

} // namespace transmute::win64
