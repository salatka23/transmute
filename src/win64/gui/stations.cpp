#include "win64/gui/stations.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <string>

namespace transmute::win64::stations {
namespace {

using Word = std::uint32_t;

constexpr std::string_view names[]{
    "GetProcessWindowStation", "SetProcessWindowStation", "GetThreadDesktop", "SetThreadDesktop",
    "GetUserObjectInformationW", "GetUserObjectInformationA", "CloseDesktop", "CloseWindowStation",
    "CreateDesktopW", "CreateDesktopA", "CreateWindowStationW", "CreateWindowStationA", "OpenDesktopW",
    "OpenDesktopA", "OpenInputDesktop", "OpenWindowStationW", "OpenWindowStationA", "SwitchDesktop",
};

constexpr Va interactive = 0x5fd00, standard = 0x5fd04, first_created = 0x5fd08, last_created = 0x5fdfc;

struct Object {
    bool station{};
    std::u16string name;
    Va owner{}; // the station of a desktop
};

// Handles name objects; every open or create returns a distinct handle.
// The predefined handles are the process station and the thread desktop.
std::mutex lock;
std::map<Va, Object> objects{{interactive, {true, u"WinSta0", 0}}, {standard, {false, u"Default", interactive}}};
std::map<Va, Va> handles{{interactive, interactive}, {standard, standard}};
Va process_station = interactive;
std::map<Word, Va> thread_desktops;

const Object* resolve(Va handle) {
    auto it = handles.find(handle);
    return it == handles.end() ? nullptr : &objects.at(it->second);
}

Va open(Call& c, Va object) {
    for (Va id = first_created; id <= last_created; id += 4)
        if (!handles.contains(id)) {
            handles.emplace(id, object);
            return id;
        }
    c.error(8);
    return 0;
}

std::u16string folded(std::u16string text) {
    for (auto& ch : text) if (ch >= u'a' && ch <= u'z') ch -= 32;
    return text;
}

std::u16string text(Call& c, Va address, bool wide) {
    if (!address) return {};
    if (wide) return c.wide(address, 260);
    std::u16string out;
    for (char ch : c.narrow(address, 260)) out += char16_t(static_cast<unsigned char>(ch));
    return out;
}

Va fail(Call& c, Word error) {
    c.error(error);
    return 0;
}

Va find(std::u16string_view name, bool station, Va owner) {
    for (auto& [id, object] : objects)
        if (object.station == station && object.owner == owner && folded(object.name) == folded(std::u16string(name)))
            return id;
    return 0;
}

Va create(Call& c, std::u16string name, bool station, Va owner) {
    if (name.empty() || name.find(u'\\') != name.npos) return fail(c, 123); // ERROR_INVALID_NAME
    if (auto existing = find(name, station, owner)) {
        const auto handle = open(c, existing);
        if (handle) c.error(183); // ERROR_ALREADY_EXISTS: the existing object is opened
        return handle;
    }
    const auto handle = open(c, 0);
    if (!handle) return 0;
    // The object takes the id of its first handle.
    objects.emplace(handle, Object{station, std::move(name), owner});
    handles[handle] = handle;
    c.error(0);
    return handle;
}

Va information(Call& c, bool wide) {
    const auto found = resolve(c.arg(0));
    if (!found) return fail(c, 6);
    const auto& object = *found;
    const Word index = Word(c.arg(1));
    const Va buffer = c.arg(2), needed = c.arg(4);
    const Word capacity = Word(c.arg(3));
    std::string bytes;
    auto put_text = [&](std::u16string_view value) {
        if (wide) bytes.assign(reinterpret_cast<const char*>(value.data()), value.size() * 2), bytes.append(2, '\0');
        else { for (auto ch : value) bytes += char(ch); bytes += '\0'; }
    };
    switch (index) {
    case 1: { // UOI_FLAGS: USEROBJECTFLAGS { fInherit, fReserved, dwFlags }
        Word flags[3]{0, 0, object.station ? (object.name == u"WinSta0" ? 1u : 0u) : 0u}; // WSF_VISIBLE
        bytes.assign(reinterpret_cast<const char*>(flags), sizeof(flags));
        break;
    }
    case 2: put_text(object.name); break;                                 // UOI_NAME
    case 3: put_text(object.station ? u"WindowStation" : u"Desktop"); break; // UOI_TYPE
    case 4: break;                                                         // UOI_USER_SID: none
    case 5: { // UOI_HEAPSIZE in KB, desktops only
        if (object.station) return fail(c, 87);
        const Word size = 20480;
        bytes.assign(reinterpret_cast<const char*>(&size), 4);
        break;
    }
    case 6: { // UOI_IO: whether the desktop receives input
        if (object.station) return fail(c, 87);
        const Word io = handles.at(c.arg(0)) == standard;
        bytes.assign(reinterpret_cast<const char*>(&io), 4);
        break;
    }
    default: return fail(c, 87);
    }
    if (needed) c.memory.write(needed, Word(bytes.size()));
    if (bytes.size() > capacity || (!buffer && !bytes.empty())) return fail(c, 122);
    if (!bytes.empty()) c.memory.write(buffer, bytes.data(), bytes.size());
    return 1;
}

} // namespace

bool supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    std::scoped_lock guard(lock);
    const bool wide = name.ends_with('W');
    if (name == "GetProcessWindowStation") return process_station;
    if (name == "GetThreadDesktop") {
        // Every thread of this process starts on the Default desktop.
        auto it = thread_desktops.find(Word(c.arg(0)));
        return it == thread_desktops.end() ? standard : it->second;
    }
    if (name.starts_with("GetUserObjectInformation")) return information(c, wide);
    if (name == "SetProcessWindowStation") {
        auto object = resolve(c.arg(0));
        if (!object || !object->station) return fail(c, 6);
        process_station = c.arg(0);
        return 1;
    }
    if (name == "SetThreadDesktop") {
        auto object = resolve(c.arg(0));
        if (!object || object->station) return fail(c, 6);
        thread_desktops[c.thread_id()] = c.arg(0);
        return 1;
    }
    if (name.starts_with("CreateWindowStation")) return create(c, text(c, c.arg(0), wide), true, 0);
    if (name.starts_with("CreateDesktop")) return create(c, text(c, c.arg(0), wide), false, handles.at(process_station));
    if (name.starts_with("OpenWindowStation") || name.starts_with("OpenDesktop")) {
        const bool station = name.starts_with("OpenWindowStation");
        auto id = find(text(c, c.arg(0), wide), station, station ? 0 : handles.at(process_station));
        if (!id) return fail(c, 2);
        return open(c, id);
    }
    if (name == "OpenInputDesktop") return open(c, standard);
    if (name == "SwitchDesktop") {
        // Only the interactive Default desktop can receive input.
        if (!handles.contains(c.arg(0))) return fail(c, 6);
        return handles.at(c.arg(0)) == standard ? 1 : fail(c, 5);
    }
    // CloseWindowStation and CloseDesktop.
    const bool station = name == "CloseWindowStation";
    auto object = resolve(c.arg(0));
    if (!object || object->station != station) return fail(c, 6);
    if (station && c.arg(0) == process_station) return fail(c, 170); // ERROR_BUSY: in use by this process
    if (!station && (c.arg(0) == standard || std::ranges::any_of(thread_desktops, [&](auto& t) { return t.second == c.arg(0); })))
        return fail(c, 170); // a thread of this process uses it
    const auto id = handles.at(c.arg(0));
    handles.erase(c.arg(0));
    if (id >= first_created && std::ranges::none_of(handles, [&](auto& h) { return h.second == id; })) objects.erase(id);
    return 1;
}

} // namespace transmute::win64::stations
