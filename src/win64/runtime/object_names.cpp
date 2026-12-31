#include "win64/runtime/object_names.hpp"

#include "win64/runtime/files.hpp"

namespace transmute::win64 {
namespace {

std::u16string join(std::u16string_view directory, std::u16string_view name) {
    std::u16string path;
    path.reserve(directory.size() + 1 + name.size());
    path += directory;
    if (path != u"\\") path += u'\\';
    path += name;
    return path;
}
bool same(std::u16string_view a, std::u16string_view b) {
    if (a.size() != b.size()) return false;
    const auto lower = [](char16_t ch) { return ch >= u'A' && ch <= u'Z' ? ch + 32 : ch; };
    for (std::size_t i = 0; i < a.size(); ++i) {
        if ((a[i] | b[i]) >= 128) return fold_case(a) == fold_case(b);
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}

} // namespace

std::u16string_view object_type_name(ObjectType type) {
    constexpr std::u16string_view names[]{u"",u"Directory",u"SymbolicLink",u"Event",u"Mutant",u"Semaphore",u"Timer",
        u"KeyedEvent",u"Section",u"IoCompletion",u"Job",u"DebugObject",u"IoCompletionReserve",u"Thread",u"Process",
        u"Token",u"Key",u"Device"};
    return names[static_cast<unsigned>(type)];
}

ObjectNames::ObjectNames() {
    const auto keep = std::make_shared<int>(0);
    const auto directory = [&](std::u16string path) { entries_[std::move(path)] = {ObjectType::Directory,keep,keep,{}}; };
    const auto link = [&](std::u16string path, std::u16string target) {
        entries_[std::move(path)] = {ObjectType::SymbolicLink,keep,keep,std::move(target)};
    };
    const auto device = [&](std::u16string path) { entries_[std::move(path)] = {ObjectType::Device,keep,keep,{}}; };
    const std::u16string session(session_directory);
    for (const char16_t* path : {u"\\",u"\\ArcName",u"\\BaseNamedObjects",u"\\Callback",u"\\Device",u"\\Driver",
                                 u"\\FileSystem",u"\\GLOBAL??",u"\\KernelObjects",u"\\KnownDlls",u"\\NLS",
                                 u"\\ObjectTypes",u"\\RPC Control",u"\\Security",u"\\Sessions",u"\\Sessions\\0",
                                 u"\\Sessions\\1",u"\\Sessions\\1\\Windows",u"\\Sessions\\1\\Windows\\WindowStations",
                                 u"\\Sessions\\BNOLINKS",u"\\Windows"}) directory(path);
    directory(session);
    // Local, Global and Session name the same places from both directories.
    for (const std::u16string& base : {std::u16string(u"\\BaseNamedObjects"),session}) {
        link(base+u"\\Global",u"\\BaseNamedObjects");
        link(base+u"\\Local",session);
        link(base+u"\\Session",u"\\Sessions\\BNOLINKS");
    }
    link(u"\\Sessions\\BNOLINKS\\0",u"\\BaseNamedObjects");
    link(u"\\Sessions\\BNOLINKS\\1",session);
    link(u"\\??",u"\\GLOBAL??");
    link(u"\\DosDevices",u"\\??");
    link(u"\\GLOBAL??\\C:",u"\\Device\\HarddiskVolume1");
    link(u"\\GLOBAL??\\GLOBALROOT",u"");
    link(u"\\GLOBAL??\\MAILSLOT",u"\\Device\\MailSlot");
    link(u"\\GLOBAL??\\NUL",u"\\Device\\Null");
    link(u"\\GLOBAL??\\PIPE",u"\\Device\\NamedPipe");
    link(u"\\GLOBAL??\\UNC",u"\\Device\\Mup");
    for (const char16_t* path : {u"\\Device\\HarddiskVolume1",u"\\Device\\MailSlot",u"\\Device\\Mup",
                                 u"\\Device\\NamedPipe",u"\\Device\\Null"}) device(path);
    entries_[u"\\REGISTRY"] = {ObjectType::Key,keep,keep,{}};
}

std::map<std::u16string,ObjectNames::Entry>::iterator ObjectNames::child(const std::u16string& directory,
                                                                         std::u16string_view name, bool insensitive) {
    const auto live = [&](auto it) {
        if (!it->second.object.expired()) return it;
        entries_.erase(it);
        return entries_.end();
    };
    auto prefix = join(directory,name);
    if (const auto it = entries_.find(prefix); it != entries_.end()) return live(it);
    if (!insensitive) return entries_.end();
    prefix.resize(prefix.size()-name.size());
    for (auto it = entries_.lower_bound(prefix); it != entries_.end() && it->first.starts_with(prefix); ++it)
        if (same(std::u16string_view(it->first).substr(prefix.size()),name)) return live(it);
    return entries_.end();
}

void ObjectNames::bind_foreign(Foreign foreign) {
    std::lock_guard lock(mutex_);
    foreign_ = std::move(foreign);
}

ObjectNames::Found ObjectNames::find(std::u16string_view root, std::u16string_view name, bool insensitive, bool open_link) {
    Found result;
    const auto fail = [&](std::uint32_t status) { result.status = status; return result; };
    auto rest = name;
    std::u16string expanded;
    if (root.empty()) {
        if (rest.empty() || rest.front() != u'\\') return fail(nt::path_syntax);
        rest.remove_prefix(1);
        root = u"\\";
    } else if (!rest.empty() && rest.front() == u'\\') return fail(nt::path_syntax);
    std::lock_guard lock(mutex_);
    std::u16string where(root);
    for (unsigned links = 0;;) {
        if (rest.empty()) { // the directory itself
            const auto it = entries_.find(where);
            if (it == entries_.end() || it->second.object.expired()) return fail(nt::name_missing);
            result.path = where;
            result.type = it->second.type;
            result.object = it->second.object.lock();
            return result;
        }
        const auto end = rest.find(u'\\');
        const auto part = rest.substr(0,end);
        const bool last = end == rest.npos;
        if (part.empty() || (!last && end+1 == rest.size())) return fail(nt::name_invalid);
        const auto it = child(where,part,insensitive);
        if (it == entries_.end()) {
            if (!last) return fail(nt::path_missing);
            result.path = join(where,part);
            if (!foreign_) return result;
            auto other = foreign_(result.path,insensitive);
            if (other.type == ObjectType::None) return result;
            entries_.insert_or_assign(other.path,Entry{other.type,other.object,{},{}});
            return other;
        }
        const auto& entry = it->second;
        if (entry.type == ObjectType::SymbolicLink && !(last && open_link)) {
            if (++links > 32) return fail(nt::path_missing);
            // A link starts the walk again at its absolute target.
            const auto tail = last ? std::u16string_view{} : rest.substr(end+1);
            std::u16string next;
            next.reserve(entry.target.size()+tail.size());
            if (!entry.target.empty()) {
                next.append(entry.target,1);
                if (!last) next += u'\\';
            }
            next += tail;
            expanded = std::move(next);
            rest = expanded;
            where = u"\\";
            continue;
        }
        if (last) {
            result.path = it->first;
            result.type = entry.type;
            result.object = entry.object.lock();
            result.target = entry.target;
            return result;
        }
        if (entry.type != ObjectType::Directory)
            return fail(entry.type == ObjectType::Device ? nt::path_missing : nt::type_mismatch);
        where = it->first;
        rest.remove_prefix(end+1);
    }
}

bool ObjectNames::insert(const std::u16string& path, ObjectType type, const std::shared_ptr<void>& object,
                         std::u16string target) {
    std::lock_guard lock(mutex_);
    if (const auto it = entries_.find(path); it != entries_.end()) {
        if (!it->second.object.expired()) return false;
        entries_.erase(it);
    }
    entries_.emplace(path,Entry{type,object,{},std::move(target)});
    return true;
}

void ObjectNames::permanent(const std::u16string& path, bool keep) {
    std::shared_ptr<void> last; // released without the lock
    std::lock_guard lock(mutex_);
    if (const auto it = entries_.find(path); it != entries_.end()) {
        last = std::move(it->second.keep);
        it->second.keep = keep ? it->second.object.lock() : nullptr;
    }
}

std::u16string ObjectNames::link_target(const std::u16string& path) {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(path);
    return it == entries_.end() ? std::u16string{} : it->second.target;
}

std::u16string ObjectNames::path_of(const std::shared_ptr<void>& object) {
    std::lock_guard lock(mutex_);
    for (const auto& [path,entry] : entries_)
        if (!entry.object.owner_before(object) && !object.owner_before(entry.object)) return path;
    return {};
}

std::vector<ObjectNames::Child> ObjectNames::children(const std::u16string& directory) {
    std::lock_guard lock(mutex_);
    std::vector<Child> result;
    const auto prefix = join(directory,{});
    for (auto it = entries_.lower_bound(prefix); it != entries_.end() && it->first.starts_with(prefix); ++it) {
        const auto name = std::u16string_view(it->first).substr(prefix.size());
        if (name.empty() || name.find(u'\\') != name.npos || it->second.object.expired()) continue;
        result.push_back({std::u16string(name),it->second.type});
    }
    return result;
}

unsigned ObjectNames::win32_error(std::uint32_t status) {
    switch (status) {
    case nt::name_missing: return 2;
    case nt::path_missing: return 3;
    case nt::denied: return 5;
    case nt::type_mismatch: return 6;
    case nt::name_invalid: return 123;
    case nt::path_syntax: return 161;
    default: return 87;
    }
}

} // namespace transmute::win64
