// The parts of OLE32 that containers and servers of embedded objects use:
// running objects, advise holders, what the registry says of a class, menus
// and accelerators. Written from Microsoft Learn. There is no default handler
// and no data cache here, so objects without an in-process server, links and
// static objects are refused, and callers are told so.
#include "win64/runtime/ole_objects.hpp"

#include <charconv>
#include <map>

namespace transmute::win64 {
namespace {

using namespace ole;
using String = std::u16string;
using View = std::u16string_view;
constexpr std::string_view O = "ole32.dll", P = "ole.apps", D = "oledlg.dll", R = "advapi32.dll", U = "user32.dll";
constexpr Guid system_class(Dword number) { return guid(number,0,0,com_tail); }
constexpr Guid iid_runnable = system_class(0x126), iid_storage_user = system_class(0x10a), iid_object = system_class(0x112),
               iid_view = system_class(0x10d), iid_cache = system_class(0x11e), iid_data_holder = system_class(0x110), iid_ole_holder = system_class(0x111),
               iid_statdata = system_class(0x105), iid_verbs = system_class(0x104), iid_sink_base = system_class(0x10f);
constexpr Dword no_connection = 0x80040004, not_registered = 0x80040154, key_missing = 0x80040152,
                write_failed = 0x80040151, no_verbs = 0x80040180;

// ---- The registry ----------------------------------------------------------

constexpr Va classes_root = 0x80000000;
std::optional<String> value_of(Context& x, View path, View name = {}) {
    Local local(x);
    const auto out = local.room(2056);
    x.m.write<Dword>(out,2046);
    if (CoreOps::invoke(x,R,"RegGetValueW",{classes_root,local.text(path),name.empty() ? 0 : local.text(name),6,0,out+8,out})) return std::nullopt;
    return x.c.wide(out+8);
}
bool set_value(Context& x, View path, View value) {
    Local local(x);
    return !CoreOps::invoke(x,R,"RegSetKeyValueW",{classes_root,local.text(path),0,1,local.text(value),2*(value.size()+1)});
}
bool has_key(Context& x, View path) {
    Local local(x);
    const auto out = local.room(8);
    if (CoreOps::invoke(x,R,"RegOpenKeyExW",{classes_root,local.text(path),0,0x20019,out})) return false;
    CoreOps::invoke(x,R,"RegCloseKey",{x.m.read<Va>(out)});
    return true;
}
String class_key(Context& x, Va id) {
    Local local(x);
    const auto out = local.room(80);
    CoreOps::invoke(x,O,"StringFromGUID2",{id,out,39});
    return u"CLSID\\"+x.c.wide(out);
}
Dword class_from(Context& x, const String& text, Va out) {
    Local local(x);
    return Dword(CoreOps::invoke(x,O,"CLSIDFromString",{local.text(text),out}));
}
String digits(Dword value) { return service::widen(std::to_string(std::int32_t(value))); }
std::optional<std::int32_t> number(View text) {
    const auto narrow = service::narrow(text);
    const auto start = narrow.find_first_not_of(' ');
    std::int32_t out = 0;
    if (start == std::string::npos) return std::nullopt;
    const auto end = std::from_chars(narrow.data()+start,narrow.data()+narrow.size(),out);
    return end.ec == std::errc{} ? std::optional(out) : std::nullopt;
}

Va user_type(Context& x) { // OleRegGetUserType(class, form, out**)
    if (!x.arg(2)) return invalid;
    x.m.write<Va>(x.arg(2),0);
    const auto key = class_key(x,x.arg(0));
    if (!has_key(x,key)) return not_registered;
    std::optional<String> text;
    if (x.arg32(1) != 1) text = value_of(x,key+u"\\AuxUserType\\"+digits(x.arg32(1))); // USERCLASSTYPE_FULL is the class's own name
    if (!text) text = value_of(x,key);
    if (!text) return key_missing;
    const auto out = task_string(x,*text);
    x.m.write(x.arg(2),out);
    return out ? ok : no_memory;
}
Va misc_status(Context& x) { // OleRegGetMiscStatus(class, aspect, out*)
    if (!x.arg(2)) return invalid;
    x.m.write<Dword>(x.arg(2),0);
    const auto key = class_key(x,x.arg(0));
    if (!has_key(x,key)) return not_registered;
    auto text = value_of(x,key+u"\\MiscStatus\\"+digits(x.arg32(1)));
    if (!text) text = value_of(x,key+u"\\MiscStatus");
    if (text) x.m.write(x.arg(2),number(*text).value_or(0));
    return ok;
}

// ---- Enumerators -----------------------------------------------------------

struct Verb { std::int32_t id{}; String name{}; Dword flags{}, attributes{}; };
// One FORMATETC and sink of an advise holder; the device block is ours.
struct Advice { std::array<std::uint8_t,32> format{}; Dword flags{}; Va sink{}; Dword cookie{}; };
struct List {
    std::vector<Verb> verbs;
    std::vector<Advice> advice; // each holds a reference to its sink
    std::size_t at{};
    std::size_t size() const { return verbs.size()+advice.size(); }
};
struct Lists { std::map<Va,std::shared_ptr<List>> list; };
constexpr const char* lists_key = "ole.lists";
std::shared_ptr<List> list_of(Context& x) {
    const auto block = self(x);
    return CoreOps::with_state<Lists>(x,lists_key,[&](Lists& s) { return s.list.at(block); });
}
void destroy_list(Context& x, Va block) {
    const auto it = CoreOps::with_state<Lists>(x,lists_key,[&](Lists& s) { return s.list.extract(block).mapped(); });
    for (const auto& one : it->advice) {
        com_release(x,one.sink);
        Va device;
        std::memcpy(&device,one.format.data()+8,8);
        task_free(x,device);
    }
}
constexpr std::string_view list_methods[]{"e.next","e.skip","e.reset","e.clone"};
constexpr Guid verb_ids[]{iid_verbs}, statdata_ids[]{iid_statdata};
constexpr Interface verb_faces[]{{verb_ids,list_methods}}, statdata_faces[]{{statdata_ids,list_methods}};
constexpr Class verb_class{P,verb_faces,destroy_list}, statdata_class{P,statdata_faces,destroy_list};

Va copy_device(Context& x, Va device) { // a DVTARGETDEVICE starts with its size
    if (!device) return 0;
    const auto size = x.m.read<Dword>(device);
    const auto out = CoreOps::invoke(x,O,"CoTaskMemAlloc",{size});
    if (!out) return 0;
    service::Bytes data(size);
    x.m.read(device,data.data(),size);
    x.m.write(out,data.data(),size);
    return out;
}
Advice copy(Context& x, const Advice& from) { // another holder of the same sink
    auto out = from;
    Va device;
    std::memcpy(&device,from.format.data()+8,8);
    device = copy_device(x,device);
    std::memcpy(out.format.data()+8,&device,8);
    com_add_ref(x,out.sink);
    return out;
}
Va publish(Context& x, const Class& type, List value, Va out) {
    const auto block = create(x,type);
    if (!block) return no_memory;
    CoreOps::with_state<Lists>(x,lists_key,[&](Lists& s) { return s.list[block] = std::make_shared<List>(std::move(value)), 0; });
    x.m.write(out,face(block));
    return ok;
}
Va next(Context& x) { // Next(count, out[], fetched*)
    const auto it = list_of(x);
    const auto count = x.arg32(1);
    if (!x.arg(2)) return invalid;
    Dword got = 0;
    for (; got < count && it->at < it->size(); ++got, ++it->at) {
        if (!it->verbs.empty()) {
            const auto& verb = it->verbs[it->at];
            const auto to = x.arg(2)+24*Va{got};
            x.m.write(to,verb.id);
            x.m.write(to+8,task_string(x,verb.name));
            x.m.write(to+16,verb.flags);
            x.m.write(to+20,verb.attributes);
        } else {
            const auto one = copy(x,it->advice[it->at]);
            const auto to = x.arg(2)+56*Va{got};
            x.m.write(to,one.format);
            x.m.write(to+32,one.flags);
            x.m.write(to+40,one.sink);
            x.m.write(to+48,one.cookie);
        }
    }
    if (x.arg(3)) x.m.write(x.arg(3),got);
    return got == count ? ok : no;
}

Va enum_verbs(Context& x) { // OleRegEnumVerbs(class, out**)
    if (!x.arg(1)) return invalid;
    x.m.write<Va>(x.arg(1),0);
    const auto key = class_key(x,x.arg(0))+u"\\Verb";
    if (!has_key(x,key)) return has_key(x,key.substr(0,key.size()-5)) ? no_verbs : not_registered;
    Local local(x);
    const auto handle = local.room(8), name = local.room(512), size = local.room(8);
    if (CoreOps::invoke(x,R,"RegOpenKeyExW",{classes_root,local.text(key),0,0x20019,handle})) return key_missing;
    List list;
    for (Dword i = 0;; ++i) {
        x.m.write<Dword>(size,255);
        if (CoreOps::invoke(x,R,"RegEnumKeyExW",{x.m.read<Va>(handle),i,name,size,0,0,0,0})) break;
        const auto id = x.c.wide(name);
        const auto number_of = number(id);
        const auto text = value_of(x,key+u"\\"+id);
        if (!number_of || !text) continue;
        // "&Edit, menu flags, OLEVERBATTRIB"
        Verb verb{*number_of};
        const auto last = text->rfind(u','), first = last == String::npos || !last ? String::npos : text->rfind(u',',last-1);
        if (first == String::npos) verb.name = text->substr(0,last);
        else {
            verb.name = text->substr(0,first);
            verb.flags = Dword(number(View(*text).substr(first+1,last-first-1)).value_or(0));
        }
        if (last != String::npos) (first == String::npos ? verb.flags : verb.attributes) = Dword(number(View(*text).substr(last+1)).value_or(0));
        list.verbs.push_back(std::move(verb));
    }
    CoreOps::invoke(x,R,"RegCloseKey",{x.m.read<Va>(handle)});
    if (list.verbs.empty()) return no_verbs;
    std::ranges::sort(list.verbs,{},&Verb::id);
    return publish(x,verb_class,std::move(list),x.arg(1));
}

// ---- Advise holders --------------------------------------------------------

struct Holder { Dword next{}; std::vector<Advice> list; };
struct Holders { std::map<Va,std::shared_ptr<Holder>> list; };
constexpr const char* holders_key = "ole.holders";
std::shared_ptr<Holder> holder(Context& x) {
    const auto block = self(x);
    return CoreOps::with_state<Holders>(x,holders_key,[&](Holders& s) { return s.list.at(block); });
}
void drop(Context& x, const Advice& one) {
    Va device;
    std::memcpy(&device,one.format.data()+8,8);
    task_free(x,device);
    com_release(x,one.sink);
}
void destroy_holder(Context& x, Va block) {
    const auto it = CoreOps::with_state<Holders>(x,holders_key,[&](Holders& s) { return s.list.extract(block).mapped(); });
    for (const auto& one : it->list) drop(x,one);
}
constexpr std::string_view data_methods[]{"d.advise","unadvise","d.enumerate","d.send"},
    ole_methods[]{"o.advise","unadvise","o.enumerate","o.rename","o.save","o.close"};
constexpr Guid data_ids[]{iid_data_holder}, ole_ids[]{iid_ole_holder};
constexpr Interface data_faces[]{{data_ids,data_methods}}, ole_faces[]{{ole_ids,ole_methods}};
constexpr Class data_class{P,data_faces,destroy_holder}, ole_class{P,ole_faces,destroy_holder};
Va new_holder(Context& x, const Class& type) {
    if (!x.arg(0)) return invalid;
    x.m.write<Va>(x.arg(0),0);
    const auto block = create(x,type);
    if (!block) return no_memory;
    CoreOps::with_state<Holders>(x,holders_key,[&](Holders& s) { return s.list[block] = std::make_shared<Holder>(), 0; });
    x.m.write(x.arg(0),face(block));
    return ok;
}
Va enumerate(Context& x, Va out) {
    if (!out) return bad_pointer;
    x.m.write<Va>(out,0);
    const auto it = holder(x);
    if (it->list.empty()) return ok; // null: there is nothing to enumerate
    List list;
    for (const auto& one : std::vector(it->list)) list.advice.push_back(copy(x,one));
    return publish(x,statdata_class,std::move(list),out);
}
// Tell every sink, which may take itself off the list while it is told.
template <class Tell> Va tell(Context& x, Tell&& one) {
    const auto it = holder(x);
    const auto list = it->list;
    for (const auto& each : list) com_add_ref(x,each.sink);
    for (const auto& each : list) one(each);
    for (const auto& each : list) com_release(x,each.sink);
    return ok;
}
constexpr Dword no_data = 1, prime_first = 2, only_once = 4, on_stop = 0x40; // ADVF_*

// Give one sink the data it asked for.
void send(Context& x, Va source, const Advice& one, Dword flags) {
    Local local(x);
    const auto format = local.value(one.format), medium = local.room(24);
    x.m.write(medium,std::array<Va,3>{});
    if (source && !((one.flags | flags) & no_data) && bad(call(x,source,3,format,medium))) return; // IDataObject::GetData
    call(x,one.sink,3,format,medium); // IAdviseSink::OnDataChange
    if (x.m.read<Dword>(medium)) CoreOps::invoke(x,O,"ReleaseStgMedium",{medium});
}
Va advise_data(Context& x) { // Advise(source, FORMATETC*, flags, sink, cookie*)
    if (!x.arg(5)) return bad_pointer;
    x.m.write<Dword>(x.arg(5),0);
    if (!x.arg(2) || !x.arg(4)) return invalid;
    Advice one;
    one.format = x.m.read<std::array<std::uint8_t,32>>(x.arg(2));
    one.flags = x.arg32(3);
    if (bad(com_query(x,x.arg(4),iid_sink_base,one.sink))) return Dword{0x80040202};
    const auto device = copy_device(x,x.m.read<Va>(x.arg(2)+8));
    std::memcpy(one.format.data()+8,&device,8);
    const auto it = holder(x);
    const bool keep = !((one.flags & prime_first) && (one.flags & only_once));
    if (keep) {
        one.cookie = ++it->next;
        it->list.push_back(one);
        x.m.write(x.arg(5),one.cookie);
    }
    if (one.flags & prime_first && x.arg(1)) {
        com_add_ref(x,one.sink);
        send(x,x.arg(1),one,0);
        com_release(x,one.sink);
    }
    if (!keep) drop(x,one);
    return ok;
}
Va unadvise(Context& x) {
    const auto it = holder(x);
    const auto found = std::ranges::find(it->list,x.arg32(1),&Advice::cookie);
    if (found == it->list.end()) return no_connection;
    const auto one = *found;
    it->list.erase(found);
    drop(x,one);
    return ok;
}
Va send_data(Context& x) { // SendOnDataChange(source, reserved, flags)
    const auto it = holder(x);
    const auto source = x.arg(1);
    const auto flags = x.arg32(3);
    return tell(x,[&](const Advice& one) {
        if (one.flags & on_stop && !(flags & on_stop)) return;
        send(x,source,one,flags);
        if (one.flags & only_once) {
            const auto found = std::ranges::find(it->list,one.cookie,&Advice::cookie);
            if (found != it->list.end()) { const auto gone = *found; it->list.erase(found); drop(x,gone); }
        }
    });
}

// ---- Objects ---------------------------------------------------------------

Dword run(Context& x, Va object) {
    Va runnable{};
    if (bad(com_query(x,object,iid_runnable,runnable))) return ok; // an object without states always runs
    const auto hr = call(x,runnable,4,0);
    com_release(x,runnable);
    return hr;
}

// Render what the container asked for: run the object and cache its picture.
Dword render(Context& x, Va object, Dword how, Va format) {
    if (how != 1 && how != 2) return ok; // OLERENDER_DRAW, _FORMAT
    if (const auto hr = run(x,object); bad(hr)) return hr;
    Va cache{};
    if (bad(com_query(x,object,iid_cache,cache))) return ok;
    Local local(x);
    if (!format) {
        struct { std::uint16_t clip{}, pad[3]{}; Va device{}; Dword aspect{1}; std::int32_t index{-1}; Dword medium{}, tail{}; } any;
        format = local.value(any);
    }
    const auto hr = call(x,cache,3,format,prime_first,local.room(8));
    com_release(x,cache);
    return hr;
}
// SETCLIENTSITEFIRST (131072) in the object's status decides the order.
bool site_first(Context& x, Va object) {
    Local local(x);
    const auto status = local.value(Dword{0});
    return !bad(call(x,object,22,1,status)) && x.m.read<Dword>(status) & 0x20000;
}
Dword create_object(Context& x, Va id, Va& unknown) {
    Local local(x);
    const auto place = local.value(Va{0});
    const auto hr = Dword(CoreOps::invoke(x,O,"CoCreateInstance",{id,0,3,local.value(iid_unknown),place}));
    unknown = bad(hr) ? 0 : x.m.read<Va>(place);
    return hr;
}
Dword start(Context& x, Va unknown, Va site, Va storage, bool load) {
    Va object{};
    bool first = false;
    if (site) {
        if (const auto hr = com_query(x,unknown,iid_object,object); bad(hr)) return hr;
        first = site_first(x,object);
    }
    Dword hr = ok;
    if (first) hr = call(x,object,3,site);
    if (!bad(hr) && storage) {
        Va persist{};
        hr = com_query(x,unknown,iid_storage_user,persist);
        if (!bad(hr)) hr = call(x,persist,load ? 6 : 5,storage); // Load, InitNew
        com_release(x,persist);
    }
    if (!bad(hr) && site && !first) hr = call(x,object,3,site);
    com_release(x,object);
    return hr;
}
Va create_embedded(Context& x) { // OleCreate(class, iid, render, FORMATETC*, site, storage, out**)
    if (!x.arg(6)) return invalid;
    x.m.write<Va>(x.arg(6),0);
    if (!x.arg(0) || !x.arg(1)) return invalid;
    Va unknown{};
    if (const auto hr = create_object(x,x.arg(0),unknown); bad(hr)) return hr;
    auto hr = x.arg(5) ? Dword(CoreOps::invoke(x,O,"WriteClassStg",{x.arg(5),x.arg(0)})) : ok;
    if (!bad(hr)) hr = start(x,unknown,x.arg(4),x.arg(5),false);
    if (!bad(hr)) hr = render(x,unknown,x.arg32(2),x.arg(3));
    if (!bad(hr)) hr = call(x,unknown,0,x.arg(1),x.arg(6));
    com_release(x,unknown);
    return hr;
}
Va load_embedded(Context& x) { // OleLoad(storage, iid, site, out**)
    if (!x.arg(3)) return invalid;
    x.m.write<Va>(x.arg(3),0);
    if (!x.arg(0) || !x.arg(1)) return invalid;
    Local local(x);
    const auto id = local.room(16);
    if (const auto hr = Dword(CoreOps::invoke(x,O,"ReadClassStg",{x.arg(0),id})); bad(hr)) return hr;
    Va unknown{};
    if (const auto hr = create_object(x,id,unknown); bad(hr)) return hr;
    auto hr = start(x,unknown,x.arg(2),x.arg(0),true);
    if (!bad(hr)) hr = call(x,unknown,0,x.arg(1),x.arg(3));
    com_release(x,unknown);
    return hr;
}
Va draw(Context& x) { // OleDraw(object, aspect, HDC, bounds*)
    if (!x.arg(0)) return invalid;
    Va view{};
    if (bad(com_query(x,x.arg(0),iid_view,view))) return Dword{0x80040069}; // DV_E_NOIVIEWOBJECT
    Local local(x);
    Va bounds{};
    if (x.arg(3)) { // RECTL is RECT with other names
        const auto rectangle = x.m.read<std::array<std::int32_t,4>>(x.arg(3));
        bounds = local.value(rectangle);
    }
    // Draw(aspect, index, aspect data, device, target dc, dc, bounds, window bounds, continue, parameter)
    const auto hr = call(x,view,3,x.arg32(1),Va(-1),0,0,0,x.arg(2),bounds,0,0,0);
    com_release(x,view);
    return hr;
}

Dword format_named(Context& x, View name) {
    Local local(x);
    return Dword(CoreOps::invoke(x,U,"RegisterClipboardFormatW",{local.text(name)}));
}
bool offers(Context& x, Va source, Dword format, Dword media) {
    struct { std::uint16_t clip, pad[3]{}; Va device{}; Dword aspect{1}; std::int32_t index{-1}; Dword medium{}, tail{}; } wanted{std::uint16_t(format)};
    wanted.medium = media;
    Local local(x);
    return call(x,source,5,local.value(wanted)) == ok; // QueryGetData
}
bool offers_any(Context& x, Va source, std::initializer_list<View> names) {
    return std::ranges::any_of(names,[&](View name) { return offers(x,source,format_named(x,name),0xf); });
}

// ---- Menus and accelerators ------------------------------------------------

// The command an accelerator table gives for a key message.
std::optional<Dword> accelerator(Context& x, Va table, Dword count, Va message) {
    if (!table || !message) return std::nullopt;
    const auto kind = x.m.read<Dword>(message+8);
    const auto key = x.m.read<Va>(message+16);
    const auto data = x.m.read<Va>(message+24);
    const bool down = kind == 0x100 || kind == 0x104, typed = kind == 0x102 || kind == 0x106;
    if (!down && !typed) return std::nullopt;
    count = std::min(count,Dword(CoreOps::invoke(x,U,"CopyAcceleratorTableW",{table,0,0})));
    if (!count) return std::nullopt;
    Local local(x);
    const auto entries = local.room(6*std::size_t{count});
    CoreOps::invoke(x,U,"CopyAcceleratorTableW",{table,entries,count});
    const auto held = [&](Dword which) { return CoreOps::invoke(x,U,"GetKeyState",{which}) & 0x8000 ? true : false; };
    const Dword state = (held(0x10) ? 4 : 0) | (held(0x11) ? 8 : 0) | (data & 0x20000000 ? 16 : 0); // FSHIFT, FCONTROL, FALT
    for (Dword i = 0; i < count; ++i) {
        const auto flags = x.m.read<std::uint8_t>(entries+6*i);
        if (x.m.read<std::uint16_t>(entries+6*i+2) != key) continue;
        const bool virtual_key = flags & 1;
        if (virtual_key ? down && (flags & 28u) == state : typed && bool(flags & 16) == bool(state & 16))
            return x.m.read<std::uint16_t>(entries+6*i+4);
    }
    return std::nullopt;
}

Va refuse(Context&) { return not_implemented; }

} // namespace

std::span<const CoreOps::Entry> CoreOps::ole() {
    static constexpr Entry table[]{
        {O,"OleRegGetUserType",user_type},{O,"OleRegGetMiscStatus",misc_status},{O,"OleRegEnumVerbs",enum_verbs},
        {O,"CoGetTreatAsClass",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return invalid;
            if (const auto other = value_of(x,class_key(x,x.arg(0))+u"\\TreatAs"))
                return bad(class_from(x,*other,x.arg(1))) ? Dword{0x80040153} : ok; // REGDB_E_INVALIDVALUE
            x.m.write(x.arg(1),x.m.read<Guid>(x.arg(0)));
            return no;
        }},
        {O,"CoTreatAsClass",[](Context& x) -> Va { // (class, the class to use, or zeros to undo)
            if (!x.arg(0) || !x.arg(1)) return invalid;
            const auto from = x.m.read<Guid>(x.arg(0)), to = x.m.read<Guid>(x.arg(1));
            const auto key = class_key(x,x.arg(0));
            if (!has_key(x,key)) return not_registered;
            if (from == to) return write_failed;
            // Undoing goes back to AutoTreatAs when the class names one.
            const auto other = to == Guid{} ? value_of(x,key+u"\\AutoTreatAs") : class_key(x,x.arg(1)).substr(6);
            if (other) return set_value(x,key+u"\\TreatAs",*other) ? ok : write_failed;
            Local local(x);
            const auto gone = CoreOps::invoke(x,R,"RegDeleteKeyW",{classes_root,local.text(key+u"\\TreatAs")});
            return !gone || gone == 2 ? ok : write_failed;
        }},
        {O,"OleGetAutoConvert",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return invalid;
            x.m.write(x.arg(1),Guid{});
            const auto key = class_key(x,x.arg(0));
            if (!has_key(x,key)) return not_registered;
            const auto other = value_of(x,key+u"\\AutoConvertTo");
            return other ? class_from(x,*other,x.arg(1)) : key_missing;
        }},
        {O,"OleSetAutoConvert",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return invalid;
            const auto key = class_key(x,x.arg(0));
            if (!has_key(x,key)) return not_registered;
            if (x.m.read<Guid>(x.arg(1)) != Guid{}) return set_value(x,key+u"\\AutoConvertTo",class_key(x,x.arg(1)).substr(6)) ? ok : write_failed;
            Local local(x);
            const auto gone = CoreOps::invoke(x,R,"RegDeleteKeyW",{classes_root,local.text(key+u"\\AutoConvertTo")});
            return !gone || gone == 2 ? ok : write_failed;
        }},

        {O,"CreateDataAdviseHolder",[](Context& x) { return new_holder(x,data_class); }},
        {O,"CreateOleAdviseHolder",[](Context& x) { return new_holder(x,ole_class); }},
        {P,"d.advise",advise_data},{P,"unadvise",unadvise},{P,"d.send",send_data},
        {P,"d.enumerate",[](Context& x) { return enumerate(x,x.arg(1)); }},
        {P,"o.enumerate",[](Context& x) { return enumerate(x,x.arg(1)); }},
        {P,"o.advise",[](Context& x) -> Va { // Advise(sink, cookie*)
            if (!x.arg(2)) return bad_pointer;
            x.m.write<Dword>(x.arg(2),0);
            if (!x.arg(1)) return invalid;
            const auto it = holder(x);
            Advice one;
            one.sink = x.arg(1);
            com_add_ref(x,one.sink);
            one.cookie = ++it->next;
            it->list.push_back(one);
            x.m.write(x.arg(2),one.cookie);
            return ok;
        }},
        {P,"o.rename",[](Context& x) { return tell(x,[&](const Advice& one) { call(x,one.sink,5,x.arg(1)); }); }},
        {P,"o.save",[](Context& x) { return tell(x,[&](const Advice& one) { call(x,one.sink,6); }); }},
        {P,"o.close",[](Context& x) { return tell(x,[&](const Advice& one) { call(x,one.sink,7); }); }},
        {P,"e.next",next},
        {P,"e.skip",[](Context& x) -> Va {
            const auto it = list_of(x);
            const auto step = std::min<std::size_t>(x.arg32(1),it->size()-it->at);
            it->at += step;
            return step == x.arg32(1) ? ok : no;
        }},
        {P,"e.reset",[](Context& x) -> Va { list_of(x)->at = 0; return ok; }},
        {P,"e.clone",[](Context& x) -> Va {
            if (!x.arg(1)) return invalid;
            const auto it = list_of(x);
            List other;
            other.at = it->at;
            other.verbs = it->verbs;
            for (const auto& one : it->advice) other.advice.push_back(copy(x,one));
            return publish(x,it->verbs.empty() ? statdata_class : verb_class,std::move(other),x.arg(1));
        }},

        {O,"OleRun",[](Context& x) -> Va { return x.arg(0) ? run(x,x.arg(0)) : invalid; }},
        {O,"OleIsRunning",[](Context& x) -> Va {
            Va runnable{};
            if (!x.arg(0)) return 0;
            if (bad(com_query(x,x.arg(0),iid_runnable,runnable))) return 1;
            const auto answer = call(x,runnable,5);
            com_release(x,runnable);
            return answer;
        }},
        {O,"OleLockRunning",[](Context& x) -> Va { // (object, lock, last unlock closes)
            Va runnable{};
            if (!x.arg(0)) return invalid;
            if (bad(com_query(x,x.arg(0),iid_runnable,runnable))) return ok;
            const auto hr = call(x,runnable,6,x.arg32(1),x.arg32(2));
            com_release(x,runnable);
            return hr;
        }},
        {O,"OleSetContainedObject",[](Context& x) -> Va {
            Va runnable{};
            if (!x.arg(0)) return invalid;
            if (bad(com_query(x,x.arg(0),iid_runnable,runnable))) return ok;
            const auto hr = call(x,runnable,7,x.arg32(1));
            com_release(x,runnable);
            return hr;
        }},
        // A visible object keeps itself alive as if from outside.
        {O,"OleNoteObjectVisible",[](Context& x) -> Va {
            return x.arg(0) ? Dword(CoreOps::invoke(x,O,"CoLockObjectExternal",{x.arg(0),x.arg32(1),1})) : invalid;
        }},
        // Proxies are only made inside one process here, and end with it.
        {O,"CoDisconnectObject",[](Context& x) -> Va { return x.arg(0) ? ok : invalid; }},
        {O,"CoIsHandlerConnected",[](Context& x) -> Va { return x.arg(0) != 0; }},
        {O,"OleDraw",draw},{O,"OleCreate",create_embedded},{O,"OleLoad",load_embedded},
        {O,"OleSave",[](Context& x) -> Va { // (IPersistStorage*, storage, same as loaded)
            if (!x.arg(0) || !x.arg(1)) return invalid;
            Local local(x);
            const auto id = local.room(16);
            auto hr = call(x,x.arg(0),3,id); // GetClassID
            if (!bad(hr)) hr = Dword(CoreOps::invoke(x,O,"WriteClassStg",{x.arg(1),id}));
            if (!bad(hr)) hr = call(x,x.arg(0),7,x.arg(1),x.arg32(2)); // Save
            if (!bad(hr)) hr = call(x,x.arg(1),9,0); // IStorage::Commit
            return hr;
        }},
        {O,"CreateDataCache",refuse},{O,"OleCreateFromData",refuse},{O,"OleCreateLinkFromData",refuse},{O,"OleCreateFromFile",refuse},
        {O,"OleCreateLinkToFile",refuse},{O,"OleCreateLink",refuse},{O,"OleCreateStaticFromData",refuse},{O,"OleCreateDefaultHandler",refuse},
        {O,"OleGetIconOfClass",[](Context&) -> Va { return 0; }},{O,"OleGetIconOfFile",[](Context&) -> Va { return 0; }},
        {O,"OleQueryCreateFromData",[](Context& x) -> Va {
            if (!x.arg(0)) return invalid;
            if (offers_any(x,x.arg(0),{u"Embedded Object",u"Embed Source",u"FileName",u"FileNameW"})) return ok;
            // CF_METAFILEPICT, CF_ENHMETAFILE, CF_DIB and CF_BITMAP make a static object.
            for (const auto& [format,medium] : {std::pair<Dword,Dword>{3,32},{14,64},{8,1},{2,16}})
                if (offers(x,x.arg(0),format,medium)) return Dword{0x40001}; // OLE_S_STATIC
            return no;
        }},
        {O,"OleQueryLinkFromData",[](Context& x) -> Va {
            if (!x.arg(0)) return invalid;
            return offers_any(x,x.arg(0),{u"Link Source",u"FileName",u"FileNameW"}) ? ok : no;
        }},

        {O,"IsAccelerator",[](Context& x) -> Va { // (table, count, MSG*, command*)
            const auto command = accelerator(x,x.arg(0),x.arg32(1),x.arg(2));
            if (x.arg(3)) x.m.write(x.arg(3),std::uint16_t(command.value_or(0)));
            return command.has_value();
        }},
        {O,"OleTranslateAccelerator",[](Context& x) -> Va { // (frame, OLEINPLACEFRAMEINFO*, MSG*)
            if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return invalid;
            const auto command = accelerator(x,x.m.read<Va>(x.arg(1)+16),x.m.read<Dword>(x.arg(1)+24),x.arg(2));
            return command ? call(x,x.arg(0),14,x.arg(2),*command) : no;
        }},
        // The descriptor is the menu and the widths of its six groups.
        {O,"OleCreateMenuDescriptor",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return 0;
            const auto handle = CoreOps::invoke(x,"kernel32.dll","GlobalAlloc",{0x42,32});
            const auto at = handle ? CoreOps::invoke(x,"kernel32.dll","GlobalLock",{handle}) : 0;
            if (!at) return 0;
            x.m.write(at,x.arg(0));
            x.m.write(at+8,x.m.read<std::array<Dword,6>>(x.arg(1)));
            CoreOps::invoke(x,"kernel32.dll","GlobalUnlock",{handle});
            return handle;
        }},
        {O,"OleDestroyMenuDescriptor",[](Context& x) -> Va { return CoreOps::invoke(x,"kernel32.dll","GlobalFree",{x.arg(0)}) ? invalid : ok; }},
        // Without a descriptor this ends the sharing. Sharing a menu needs a
        // filter on the frame's messages, which is not there.
        {O,"OleSetMenuDescriptor",[](Context& x) -> Va { return x.arg(0) ? not_implemented : ok; }},

        {D,"OleUIAddVerbMenuW",[](Context& x) -> Va { // (object, type name, menu, position, first id, last id, convert, convert id, HMENU*)
            if (x.arg(8)) x.m.write<Va>(x.arg(8),0);
            if (!x.arg(2)) return 0;
            Local local(x);
            constexpr Dword by_position = 0x400, gray = 1;
            CoreOps::invoke(x,U,"DeleteMenu",{x.arg(2),x.arg32(3),by_position});
            const auto insert = [&](Va menu, Dword at, Dword flags, Va id, const String& text) {
                CoreOps::invoke(x,U,"InsertMenuW",{menu,at,by_position | flags,id,local.text(text)});
            };
            Va list{};
            std::vector<Verb> verbs;
            const auto place = local.value(Va{0});
            if (x.arg(0) && call(x,x.arg(0),12,place) == ok) list = x.m.read<Va>(place); // EnumVerbs
            const auto one = local.room(24);
            while (list && call(x,list,3,1,one,0) == ok) {
                const auto name = x.m.read<Va>(one+8);
                const auto id = x.m.read<std::int32_t>(one);
                if (id >= 0 && x.m.read<Dword>(one+20) & 2 && name) // OLEVERBATTRIB_ONCONTAINERMENU
                    verbs.push_back({id,x.c.wide(name),x.m.read<Dword>(one+16)});
                task_free(x,name);
            }
            com_release(x,list);
            const auto type = x.arg(1) ? x.c.wide(x.arg(1)) : String(u"Object");
            if (verbs.empty()) { insert(x.arg(2),x.arg32(3),gray,x.arg32(4),u"&Object"); return 0; }
            if (verbs.size() == 1 && !x.arg32(6)) {
                insert(x.arg(2),x.arg32(3),verbs[0].flags,x.arg32(4)+Dword(verbs[0].id),verbs[0].name+u" "+type+u" &Object");
                return 1;
            }
            const auto popup = CoreOps::invoke(x,U,"CreatePopupMenu",{});
            Dword at = 0;
            for (const auto& verb : verbs) insert(popup,at++,verb.flags,x.arg32(4)+Dword(verb.id),verb.name);
            if (x.arg32(6)) {
                insert(popup,at++,0x800,0,u"");
                insert(popup,at++,0,x.arg32(7),u"Con&vert...");
            }
            insert(x.arg(2),x.arg32(3),0x10,popup,type+u" &Object");
            if (x.arg(8)) x.m.write(x.arg(8),popup);
            return 1;
        }},
        {D,"OleUIUpdateLinksW",[](Context&) -> Va { return 0; }}, // no links exist, and FALSE is "not updated"
    };
    return table;
}

} // namespace transmute::win64
