#include "win64/gui/stations.hpp"
#include "win64/gui/scratch.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace transmute::win64::stations {
namespace {

using Word = std::uint32_t;

constexpr std::string_view names[]{
    "GetProcessWindowStation", "SetProcessWindowStation", "GetThreadDesktop", "SetThreadDesktop",
    "GetUserObjectInformationW", "GetUserObjectInformationA", "CloseDesktop", "CloseWindowStation",
    "CreateDesktopW", "CreateDesktopA", "CreateWindowStationW", "CreateWindowStationA", "OpenDesktopW",
    "OpenDesktopA", "OpenInputDesktop", "OpenWindowStationW", "OpenWindowStationA", "SwitchDesktop",
    "SetUserObjectInformationW", "SetUserObjectInformationA", "EnumDesktopsW", "EnumDesktopsA",
    "EnumWindowStationsW", "EnumWindowStationsA",
};

constexpr Va interactive = 0x5fd00, standard = 0x5fd04, first_created = 0x5fd08, last_created = 0x5fdfc;

struct Object {
    bool station{};
    std::u16string name;
    Va owner{}; // the station of a desktop
    Word flags{}; // USEROBJECTFLAGS.dwFlags
};

// Handles name objects; every open or create returns a distinct handle.
// The predefined handles are the process station and the thread desktop.
struct State {
    std::mutex lock;
    std::map<Va, Object> objects{{interactive, {true, u"WinSta0", 0, 1}}, {standard, {false, u"Default", interactive}}};
    std::map<Va, Va> handles{{interactive, interactive}, {standard, standard}};
    std::map<Word, Va> thread_desktops;
};
State& state() { // created on first use, not at launch
    static State value;
    return value;
}
Va process_station = interactive;
std::atomic<bool> timer_suppression{true};

const Object* resolve(Va handle) {
    auto& [lock, objects, handles, thread_desktops] = state();
    auto it = handles.find(handle);
    return it == handles.end() ? nullptr : &objects.at(it->second);
}

Va open(Call& c, Va object) {
    auto& handles = state().handles;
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
    for (auto& [id, object] : state().objects)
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
    state().objects.emplace(handle, Object{station, std::move(name), owner});
    state().handles[handle] = handle;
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
        Word flags[3]{0, 0, object.flags}; // WSF_VISIBLE 1 on the interactive station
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
        const Word io = state().handles.at(c.arg(0)) == standard;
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

// SetUserObjectInformation(handle, index, data, bytes)
Va set_information(Call& c) {
    const Word index = Word(c.arg(1)), size = Word(c.arg(3));
    if (index == 7) { // for the process, whichever handle names it
        if (!c.arg(2) || size != 4) return fail(c, 87);
        timer_suppression = c.memory.read<Word>(c.arg(2)) != 0;
        return 1;
    }
    if (!resolve(c.arg(0))) return fail(c, 6);
    if (index != 1 || !c.arg(2) || size < 12) return fail(c, 87);
    state().objects.at(state().handles.at(c.arg(0))).flags = c.memory.read<Word>(c.arg(2) + 8);
    return 1;
}

// EnumDesktops(station, callback, data), EnumWindowStations(callback, data).
// The callback may use any service here, so it runs without the lock.
Va enumerate(Call& c, bool station, bool wide) {
    const Va callback = c.arg(station ? 0 : 1), data = c.arg(station ? 1 : 2);
    if (!callback) return fail(c, 87);
    std::vector<std::u16string> found;
    {
        auto& [lock, objects, handles, thread_desktops] = state();
        std::scoped_lock guard(lock);
        Va owner = 0;
        if (!station) {
            const auto handle = c.arg(0) ? c.arg(0) : process_station;
            const auto object = resolve(handle);
            if (!object || !object->station) return fail(c, 6);
            owner = handles.at(handle);
        }
        for (const auto& [id, object] : objects)
            if (object.station == station && object.owner == owner) found.push_back(object.name);
    }
    Va result = 1;
    for (const auto& name : found) {
        Scratch text(c.memory);
        if (wide) c.memory.write(text.address, name.c_str(), (name.size() + 1) * 2);
        else for (std::size_t i = 0; i <= name.size(); ++i) c.memory.write(text.address + i, char(name.c_str()[i]));
        result = Word(c.callback(callback, std::array<Va, 2>{text.address, data}));
        if (!result) break;
    }
    return result;
}

} // namespace

bool suppresses_timer_exceptions() { return timer_suppression; }

bool supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    const bool wide = name.ends_with('W');
    if (name.starts_with("Enum")) return enumerate(c, name.starts_with("EnumWindowStations"), wide);
    auto& [lock, objects, handles, thread_desktops] = state();
    std::scoped_lock guard(lock);
    if (name == "GetProcessWindowStation") return process_station;
    if (name == "GetThreadDesktop") {
        // Every thread of this process starts on the Default desktop.
        auto it = thread_desktops.find(Word(c.arg(0)));
        return it == thread_desktops.end() ? standard : it->second;
    }
    if (name.starts_with("GetUserObjectInformation")) return information(c, wide);
    if (name.starts_with("SetUserObjectInformation")) return set_information(c);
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
