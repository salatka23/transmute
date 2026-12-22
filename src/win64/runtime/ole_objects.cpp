#include "win64/runtime/ole_objects.hpp"

#include <map>

namespace transmute::win64::ole {
namespace {

constexpr std::string_view P = "ole.objects";

struct Classes {
    std::vector<const Class*> list;
    std::map<std::pair<const Class*,unsigned>,Va> tables;
};
const Class* class_of(Context& x, Va block) {
    const auto index = x.m.read<Dword>(block+4);
    return CoreOps::with_state<Classes>(x,P.data(),[&](Classes& s) { return s.list.at(index); });
}

Va table(Context& x, const Class& type, unsigned index) {
    const auto known = CoreOps::with_state<Classes>(x,P.data(),[&](Classes& s) {
        const auto found = s.tables.find({&type,index});
        return found == s.tables.end() ? Va{} : found->second;
    });
    if (known) return known;
    std::vector<Va> slots{CoreOps::service_address(x,P,"query"),CoreOps::service_address(x,P,"add"),
                          CoreOps::service_address(x,P,"release")};
    for (const auto name : type.interfaces[index].methods) slots.push_back(CoreOps::service_address(x,type.library,name));
    // Tables live as long as the process, like those of a loaded module.
    const auto address = CoreOps::invoke(x,"ole32.dll","CoTaskMemAlloc",{slots.size()*8});
    if (!address) return 0;
    x.m.write(address,slots.data(),slots.size()*8);
    return CoreOps::with_state<Classes>(x,P.data(),[&](Classes& s) { return s.tables.emplace(std::pair{&type,index},address).first->second; });
}

Dword count(Context& x, Va block, int change) {
    Dword result = 0;
    x.m.atomic_update(block,4,[&](std::uint64_t old) { return std::uint64_t{result = Dword(old)+Dword(change)}; });
    return result;
}

// ---- Connection points ----
struct Points {
    std::map<std::pair<Va,Guid>,Sinks> sinks;
    struct Point { Va owner{}; unsigned container{}; Guid id{}; };
    std::map<Va,Point> points;
};
constexpr const char* points_key = "ole.points";
constexpr std::string_view point_methods[]{"point.id","point.container","point.advise","point.unadvise","point.enumerate"};
constexpr Guid point_ids[]{iid_connection_point};
constexpr Interface point_faces[]{{point_ids,point_methods}};
void destroy_point(Context& x, Va block) {
    const auto owner = CoreOps::with_state<Points>(x,points_key,[&](Points& s) {
        const auto owner = s.points[block].owner;
        s.points.erase(block);
        return owner;
    });
    release(x,owner);
}
constexpr Class point_class{P,point_faces,destroy_point};
Points::Point point(Context& x) {
    const auto block = self(x);
    return CoreOps::with_state<Points>(x,points_key,[&](Points& s) { return s.points[block]; });
}

} // namespace

Va create(Context& x, const Class& type) {
    const auto index = CoreOps::with_state<Classes>(x,P.data(),[&](Classes& s) {
        const auto found = std::ranges::find(s.list,&type);
        if (found != s.list.end()) return Dword(found-s.list.begin());
        s.list.push_back(&type);
        return Dword(s.list.size()-1);
    });
    const auto block = CoreOps::invoke(x,"ole32.dll","CoTaskMemAlloc",{16+16*type.interfaces.size()});
    if (!block) return 0;
    x.m.write(block,std::array<Dword,4>{1,index,0,0});
    for (unsigned i = 0; i < type.interfaces.size(); ++i) x.m.write(face(block,i),std::array<Va,2>{table(x,type,i),block});
    return block;
}

bool is(Context& x, Va object, const Class& type, unsigned index) {
    const auto known = CoreOps::with_state<Classes>(x,P.data(),[&](Classes& s) {
        const auto found = s.tables.find({&type,index});
        return found == s.tables.end() ? Va{} : found->second;
    });
    return object && known && x.m.read<Va>(object) == known;
}

Dword add_ref(Context& x, Va block) { return count(x,block,1); }
Dword release(Context& x, Va block) {
    const auto left = count(x,block,-1);
    if (left) return left;
    x.m.write<Dword>(block,1); // calls on the object while it goes away do not end it again
    class_of(x,block)->destroy(x,block);
    task_free(x,block);
    return 0;
}

Dword query(Context& x, Va block, const Guid& id, Va out) {
    if (!out) return bad_pointer;
    const auto& faces = class_of(x,block)->interfaces;
    for (unsigned i = 0; i < faces.size(); ++i)
        if ((!i && id == iid_unknown) || std::ranges::find(faces[i].ids,id) != faces[i].ids.end()) {
            add_ref(x,block);
            x.m.write(out,face(block,i));
            return ok;
        }
    x.m.write<Va>(out,0);
    return no_interface;
}

Va task_string(Context& x, std::u16string_view text) {
    const auto bytes = service::encoded(text,true);
    const auto block = CoreOps::invoke(x,"ole32.dll","CoTaskMemAlloc",{bytes.size()});
    if (block) x.m.write(block,bytes.data(),bytes.size());
    return block;
}

Dword read_stream(Context& x, Va stream, std::optional<std::size_t> size, service::Bytes& out) {
    constexpr std::size_t part = 65536, most = 256u << 20;
    Local local(x);
    const auto buffer = local.room(part+8);
    while (!size || out.size() < *size) {
        const auto want = std::min(part,size ? *size-out.size() : part);
        x.m.write<Dword>(buffer+part,0);
        const auto hr = call(x,stream,3,buffer,want,buffer+part); // Read
        const auto got = std::min<std::size_t>(x.m.read<Dword>(buffer+part),want);
        if (bad(hr)) return hr;
        const auto at = out.size();
        out.resize(at+got);
        if (got) x.m.read(buffer,out.data()+at,got);
        if (got < want && (!got || size)) break;
        if (!got) break;
        if (out.size() > most) return no_memory;
    }
    return size && out.size() < *size ? no : ok;
}

Dword write_stream(Context& x, Va stream, std::span<const std::uint8_t> data) {
    Local local(x);
    const auto buffer = local.bytes(data.data(),data.size(),data.size()+16);
    const auto written = local.room(8);
    x.m.write<Dword>(written,Dword(data.size()));
    const auto hr = call(x,stream,4,buffer,data.size(),written); // Write
    return bad(hr) ? hr : x.m.read<Dword>(written) == data.size() ? ok : 0x80030070; // STG_E_MEDIUMFULL
}

Va connection_point(Context& x, Va owner, unsigned container, const Guid& id) {
    const auto block = create(x,point_class);
    if (!block) return 0;
    add_ref(x,owner);
    CoreOps::with_state<Points>(x,points_key,[&](Points& s) { return s.points[block] = {owner,container,id}, 0; });
    return face(block);
}
std::vector<Va> sinks(Context& x, Va owner, const Guid& id) {
    return CoreOps::with_state<Points>(x,points_key,[&](Points& s) {
        std::vector<Va> out;
        if (const auto found = s.sinks.find({owner,id}); found != s.sinks.end())
            for (const auto& sink : found->second.list) out.push_back(sink.object);
        return out;
    });
}
void drop_points(Context& x, Va owner) {
    std::vector<Va> objects;
    CoreOps::with_state<Points>(x,points_key,[&](Points& s) {
        for (auto it = s.sinks.begin(); it != s.sinks.end();) {
            if (it->first.first != owner) { ++it; continue; }
            for (const auto& sink : it->second.list) objects.push_back(sink.object);
            it = s.sinks.erase(it);
        }
        return 0;
    });
    for (const auto object : objects) com_release(x,object);
}

} // namespace transmute::win64::ole

namespace transmute::win64 {
std::span<const CoreOps::Entry> CoreOps::ole_objects() {
    using namespace ole;
    static constexpr Entry table[]{
        {P,"query",[](Context& x) -> Va { return ole::query(x,self(x),x.m.read<Guid>(x.arg(1)),x.arg(2)); }},
        {P,"add",[](Context& x) -> Va { return ole::add_ref(x,self(x)); }},
        {P,"release",[](Context& x) -> Va { return ole::release(x,self(x)); }},
        // https://learn.microsoft.com/windows/win32/api/ocidl/nn-ocidl-iconnectionpoint
        {P,"point.id",[](Context& x) -> Va {
            if (!x.arg(1)) return bad_pointer;
            x.m.write(x.arg(1),point(x).id);
            return ok;
        }},
        {P,"point.container",[](Context& x) -> Va {
            if (!x.arg(1)) return bad_pointer;
            const auto it = point(x);
            ole::add_ref(x,it.owner);
            x.m.write(x.arg(1),face(it.owner,it.container));
            return ok;
        }},
        {P,"point.advise",[](Context& x) -> Va {
            if (!x.arg(1) || !x.arg(2)) return bad_pointer;
            x.m.write<Dword>(x.arg(2),0);
            const auto it = point(x);
            Va sink{};
            if (bad(com_query(x,x.arg(1),it.id,sink))) return Dword{0x80040202}; // CONNECT_E_CANNOTCONNECT
            const auto cookie = with_state<Points>(x,points_key,[&](Points& s) {
                auto& list = s.sinks[{it.owner,it.id}];
                list.list.push_back({++list.next,sink});
                return list.next;
            });
            x.m.write(x.arg(2),cookie);
            return ok;
        }},
        {P,"point.unadvise",[](Context& x) -> Va {
            const auto it = point(x);
            const auto sink = with_state<Points>(x,points_key,[&](Points& s) {
                auto& list = s.sinks[{it.owner,it.id}].list;
                const auto found = std::ranges::find(list,x.arg32(1),&Sinks::Sink::cookie);
                if (found == list.end()) return Va{};
                const auto object = found->object;
                list.erase(found);
                return object;
            });
            if (!sink) return Dword{0x80040200}; // CONNECT_E_NOCONNECTION
            com_release(x,sink);
            return ok;
        }},
        {P,"point.enumerate",[](Context&) -> Va { return not_implemented; }},
    };
    return table;
}
} // namespace transmute::win64
