#include "win64/runtime/registry.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/media_types.hpp"
#include "win64/runtime/sids.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <thread>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Bytes = std::vector<std::byte>;
constexpr Va first_handle = 0x20000, handle_limit = 0x30000;
constexpr Dword query_value = 1, set_value = 2, create_sub_key = 4, enumerate_sub_keys = 8;
constexpr Dword all_access = 0xf003f;
constexpr std::size_t state_limit = 64 * 1024 * 1024;
constexpr Dword legacy_format = 0x31475254; // TRG1 stored case-folded names only
constexpr Dword named_format = 0x32475254; // TRG2 adds spelling, key classes and modification time
constexpr Dword format = 0x33475254; // TRG3 adds notification counters
constexpr Dword key_notify = 16, change_name = 1, last_set = 4, thread_agnostic = 0x10000000;
constexpr std::string_view paired[]{
    "RegOpenKey", "RegOpenKeyEx", "RegCreateKey", "RegCreateKeyEx", "RegSetValueEx",
    "RegEnumKey", "RegEnumKeyEx", "RegEnumValue", "RegQueryInfoKey", "RegQueryValue", "RegSetValue",
    "RegGetValue", "RegQueryValueEx", "RegDeleteValue", "RegDeleteKey", "RegDeleteKeyEx", "RegDeleteTree"
};

std::string_view operation(std::string_view name) {
    if (name == "RegCloseKey" || name == "RegFlushKey" || name == "RegNotifyChangeKeyValue") return name;
    if (!name.ends_with('A') && !name.ends_with('W')) return {};
    name.remove_suffix(1);
    return std::ranges::find(paired, name) == std::end(paired) ? std::string_view{} : name;
}

constexpr std::u16string_view roots[]{u"hkcr", u"hkcu", u"hklm", u"hku", u"", u"hkcc"};

std::u16string_view predefined(Va handle) {
    const auto low = static_cast<Dword>(handle);
    if (handle != low && handle != (0xffffffff00000000ULL | low)) return {};
    const auto n = low - 0x80000000u;
    return n < std::size(roots) ? roots[n] : std::u16string_view{};
}

struct Value {
    Dword type{};
    Bytes data;
    std::u16string name;
};

constexpr Va unix_epoch = 116444736000000000ULL;
Va file_time() {
    using Tick = std::chrono::duration<std::int64_t,std::ratio<1,10000000>>;
    auto elapsed = std::chrono::system_clock::now().time_since_epoch();
    return unix_epoch + std::chrono::duration_cast<Tick>(elapsed).count();
}

struct Revision {
    Va names{}, values{};
};

struct Key {
    Va id;
    std::u16string name, category;
    Va modified;
    Revision local, tree;
    std::map<std::u16string, Value> values;

    Key(Va id, std::u16string_view name, std::u16string_view category = {}, Va time = unix_epoch)
        : id(id), name(name), category(category), modified(time) {}
};

struct OpenKey {
    std::u16string path;
    Va id;
    Dword rights;
    void require(Dword bits) const {
        if ((rights & bits) != bits) throw FileError(5, "registry access denied");
    }
};

[[noreturn]] void corrupt() { throw FileError(1009, "invalid prefix registry"); }

struct Reader {
    std::span<const std::byte> remaining;
    template<class T> T scalar() {
        if (remaining.size() < sizeof(T)) corrupt();
        T value;
        std::memcpy(&value, remaining.data(), sizeof(T));
        remaining = remaining.subspan(sizeof(T));
        return value;
    }
    std::span<const std::byte> blob() {
        const auto size = scalar<Dword>();
        if (size > remaining.size()) corrupt();
        auto data = remaining.first(size);
        remaining = remaining.subspan(size);
        return data;
    }
    std::u16string name() {
        const auto bytes = blob();
        if (bytes.size() > 32767 * 4) corrupt();
        const auto text = utf16({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        if (text.find(u'\0') != text.npos || text.size() > 32767) corrupt();
        return text;
    }
};

struct Writer {
    Bytes& bytes;
    void append(const void* data, std::size_t size) {
        if (size > state_limit - bytes.size()) throw FileError(8, "prefix registry too large");
        if (!size) return;
        auto start = bytes.size();
        bytes.resize(start + size);
        std::memcpy(bytes.data() + start, data, size);
    }
    template<class T> void scalar(T value) { append(&value, sizeof(value)); }
    void blob(const void* data, std::size_t size) {
        scalar(Dword(size));
        append(data, size);
    }
    void name(std::u16string_view name) {
        const auto text = utf8(name);
        blob(text.data(), text.size());
    }
};

// A small, versioned prefix database. No Windows hive files or Darwin
// preferences are involved. A monotonically increasing identity prevents
// a deleted handle from resolving to a later key with the same spelling.
struct Store {
    Va next_id{1};
    std::map<std::u16string, Key> keys;

    explicit Store(const Bytes& bytes) {
        if (bytes.empty()) {
            for (auto root : roots) if (!root.empty()) keys.emplace(root, Key{next_id++, root});
            keys.emplace(u"hkcu\\software", Key{next_id++, u"Software"});
            keys.emplace(u"hklm\\software", Key{next_id++, u"Software"});
            media_types();
            return;
        }
        Reader r{bytes};
        const auto version = r.scalar<Dword>();
        if (version != format && version != named_format && version != legacy_format) corrupt();
        next_id = r.scalar<Va>();
        std::set<Va> identities;
        auto count = r.scalar<Dword>();
        for (Dword i = 0; i < count; ++i) {
            auto path = r.name();
            const auto id = r.scalar<Va>();
            if (!id || id >= next_id || !identities.insert(id).second) corrupt();
            const auto leaf = path.substr(path.rfind(u'\\') + 1);
            auto display = version != legacy_format ? r.name() : leaf;
            auto category = version != legacy_format ? r.name() : std::u16string{};
            auto modified = version != legacy_format ? r.scalar<Va>() : unix_epoch;
            if (display.empty() || fold_case(display) != leaf || !modified) corrupt();
            auto [key, inserted] = keys.try_emplace(std::move(path), id,display,category,modified);
            if (!inserted) corrupt();
            if (version==format) {
                key->second.local = {r.scalar<Va>(),r.scalar<Va>()};
                key->second.tree = {r.scalar<Va>(),r.scalar<Va>()};
            }
            auto values = r.scalar<Dword>();
            for (Dword j = 0; j < values; ++j) {
                auto name = r.name();
                auto type = r.scalar<Dword>();
                auto data = r.blob();
                auto folded = fold_case(name);
                if (!key->second.values.emplace(std::move(folded),
                        Value{type,{data.begin(),data.end()},std::move(name)}).second)
                    corrupt();
            }
        }
        if (!r.remaining.empty()) corrupt();
        for (auto root : roots) if (!root.empty() && !keys.contains(std::u16string(root))) corrupt();
        for (const auto& [path,key] : keys) {
            const auto separator = path.rfind(u'\\');
            if (separator == path.npos) {
                if (std::ranges::find(roots,path) == std::end(roots)) corrupt();
            } else if (!keys.contains(path.substr(0,separator))) corrupt();
        }
    }

    void media_types() {
        const auto key = [&](std::u16string parent, std::u16string_view name) -> std::pair<const std::u16string, Key>& {
            return *keys.try_emplace(parent + u'\\' + fold_case(name), next_id++, name).first;
        };
        const auto text = [](Key& k, std::u16string_view name, std::u16string value) {
            value += u'\0';
            const auto bytes = std::as_bytes(std::span(value));
            k.values.insert_or_assign(fold_case(name), Value{1, {bytes.begin(), bytes.end()}, std::u16string(name)});
        };
        const auto& types = key(u"hkcr", u"Media Type").first;
        for (const auto& t : media_type_patterns) {
            auto& k = key(key(types, t.major).first, t.sub).second;
            const auto n = k.values.empty() ? 0 : k.values.size() - 1; // beside the filter
            text(k, utf16(std::to_string(n)), std::u16string(t.pattern.begin(), t.pattern.end()));
            text(k, u"Source Filter", std::u16string(media_type::source_filter));
        }
    }

    void publish(Bytes& bytes) const {
        bytes.clear();
        Writer w{bytes};
        w.scalar(format);
        w.scalar(next_id);
        w.scalar(Dword(keys.size()));
        for (const auto& [path, key] : keys) {
            w.name(path);
            w.scalar(key.id);
            w.name(key.name);
            w.name(key.category);
            w.scalar(key.modified);
            w.scalar(key.local.names);
            w.scalar(key.local.values);
            w.scalar(key.tree.names);
            w.scalar(key.tree.values);
            w.scalar(Dword(key.values.size()));
            for (const auto& [folded, value] : key.values) {
                w.name(value.name);
                w.scalar(value.type);
                w.blob(value.data.data(), value.data.size());
            }
        }
    }

    // Separate name and value counters survive identical writes, coalesced
    // directory notifications and a child creating and deleting the same
    // value before the parent sees the commit. Propagate only tree counters.
    void change(std::u16string path, Dword filter) {
        auto& key = keys.at(path);
        key.modified = file_time();
        auto bump = [&](Revision& revision) {
            if (filter & change_name) ++revision.names;
            if (filter & last_set) ++revision.values;
        };
        bump(key.local);
        for (;;) {
            bump(keys.at(path).tree);
            const auto part = path.rfind(u'\\');
            if (part==path.npos) return;
            path.resize(part);
        }
    }

    // Enumerate immediate children only. Map order is deterministic for this
    // snapshot, but Windows does not guarantee an order between calls.
    void children(const OpenKey& base, auto&& visit) const {
        const auto prefix = base.path + u"\\";
        for (auto it = keys.lower_bound(prefix); it != keys.end() && it->first.starts_with(prefix); ++it) {
            if (it->first.find(u'\\',prefix.size()) == std::u16string::npos && !visit(it->second)) return;
        }
    }

    std::pair<OpenKey, bool> open(const OpenKey& base, std::u16string_view path, Dword rights, bool create,
                                 std::u16string_view category = {}) {
        auto full = base.path;
        bool created = false;
        while (!path.empty()) {
            const auto separator = path.find(u'\\');
            auto part = path.substr(0, separator);
            if (part.empty() || part.size() > 255) throw FileError(87, "invalid registry key component");
            path.remove_prefix(separator == path.npos ? path.size() : separator + 1);
            const auto parent = full.size();
            full += u'\\';
            full += fold_case(part);
            if (full.size() > 32767) throw FileError(206, "registry key too long");
            if (!keys.contains(full)) {
                if (!create) throw FileError(2, "key not found");
                base.require(create_sub_key);
                if (next_id == UINT64_MAX) throw FileError(8, "registry key ids exhausted");
                change(full.substr(0,parent),change_name);
                keys.try_emplace(full, next_id++,part,path.empty() ? category : std::u16string_view{},file_time());
                created = true;
            }
        }
        return {{full, keys.at(full).id, rights}, created};
    }

    void remove(const OpenKey& base, std::u16string_view subkey, bool tree) {
        if (!tree && subkey.empty()) throw FileError(87, "missing subkey");
        auto key = open(base, subkey, 0, false).first;
        auto prefix = key.path + u"\\";
        auto next = keys.lower_bound(prefix);
        bool removed = false;
        while (next != keys.end() && next->first.starts_with(prefix)) {
            if (!tree) throw FileError(5, "key has subkeys");
            next = keys.erase(next);
            removed = true;
        }
        if (subkey.empty()) {
            auto& values = keys.at(key.path).values;
            change(key.path,(removed ? change_name : 0) | (values.empty() ? 0 : last_set));
            values.clear();
        } else {
            change(key.path.substr(0,key.path.rfind(u'\\')),change_name);
            keys.erase(key.path);
        }
    }
};

bool string_type(Dword type) { return type == 1 || type == 2 || type == 7; }

Bytes to_wide(const Bytes& data) {
    if (data.empty()) return {};
    auto text = utf16({reinterpret_cast<const char*>(data.data()), data.size()});
    auto bytes = std::as_bytes(std::span(text));
    return {bytes.begin(), bytes.end()};
}

Bytes to_narrow(const Bytes& data) {
    if (data.empty()) return {};
    if (data.size() % 2) throw FileError(13, "odd UTF-16 registry byte length");
    std::u16string text(data.size() / 2, 0);
    std::memcpy(text.data(), data.data(), data.size());
    auto narrow = utf8(text);
    auto bytes = std::as_bytes(std::span(narrow));
    return {bytes.begin(), bytes.end()};
}

void writable(Memory& memory, Va address, std::size_t size) {
    if (!address) throw FileError(998, "registry output buffer");
    memory.check_write(address,size);
}

// Name and class counts exclude the NUL and are in UTF-16 code units (W)
// or guest ACP bytes (A). Value *data* sizes always remain byte counts.
struct EncodedName {
    const std::u16string& name;
    bool wide;
    std::string narrow;

    EncodedName(const std::u16string& s, bool wide)
        : name(s), wide(wide), narrow(wide ? std::string{} : utf8(s)) {}
    Dword length() const { return Dword(wide ? name.size() : narrow.size()); }
    void put(Memory& memory, Va out) const {
        if (!out) return;
        if (wide) memory.write(out,name.c_str(),(name.size()+1)*sizeof(char16_t));
        else memory.write(out,narrow.c_str(),narrow.size()+1);
    }
};

void query_info(const Store& store, const OpenKey& base, bool wide, Call& call) {
    base.require(query_value);
    auto& m = call.memory;
    const auto out = call.arg(1), length = call.arg(2);
    if (call.arg(3) || (out && !length)) throw FileError(87,"invalid key information arguments");
    const auto& key = store.keys.at(base.path);
    const EncodedName category(key.category,wide);
    const bool small = out && m.read<Dword>(length) <= category.length();
    Dword children = 0, longest = 0, longest_class = 0, value_name = 0, value_bytes = 0;
    if (call.arg(4) || call.arg(5) || call.arg(6)) {
        store.children(base,[&](const Key& child) {
            ++children;
            longest = std::max(longest,EncodedName(child.name,wide).length());
            longest_class = std::max(longest_class,EncodedName(child.category,wide).length());
            return true;
        });
    }
    if (call.arg(8) || call.arg(9)) {
        for (const auto& [folded,value] : key.values) {
            value_name = std::max(value_name,EncodedName(value.name,wide).length());
            const auto bytes = !wide && call.arg(9) && string_type(value.type)
                ? to_narrow(value.data).size() : value.data.size();
            value_bytes = std::max(value_bytes,Dword(bytes));
        }
    }
    // The virtual key has the minimal self-relative descriptor, without
    // owner, group or ACL offsets. Never expose a host file's security data.
    constexpr Dword descriptor_size = 20;
    const Dword info[]{children,longest,longest_class,Dword(key.values.size()),value_name,
                       value_bytes,descriptor_size};
    if (length) m.write(length,category.length());
    for (unsigned i=0; i<std::size(info); ++i) {
        if (const auto address = call.arg(4+i)) m.write(address,info[i]);
    }
    if (const auto stamp = call.arg(11)) m.write(stamp,key.modified);
    if (small) throw FileError(234,"insufficient key class buffer");
    category.put(m,out);
}

void enum_key(const Store& store, const OpenKey& base, bool wide, bool extended, Call& call) {
    base.require(enumerate_sub_keys);
    auto& m = call.memory;
    const auto out = call.arg(2), n = call.arg(3);
    const auto cls = extended ? call.arg(5) : 0, cn = extended ? call.arg(6) : 0;
    if (!out || (extended && (!n || call.arg(4) || (cls && !cn))))
        throw FileError(87,"invalid subkey enumeration arguments");
    const Key* child = nullptr;
    auto index = Dword(call.arg(1));
    store.children(base,[&](const Key& key) {
        if (index) { --index; return true; }
        child = &key;
        return false;
    });
    if (!child) throw FileError(259,"no more subkeys");
    const EncodedName name(child->name,wide), category(child->category,wide);
    const Dword capacity = extended ? m.read<Dword>(n) : Dword(n);
    if (capacity <= name.length() || (cls && m.read<Dword>(cn) <= category.length()))
        throw FileError(234,"insufficient subkey buffer");
    name.put(m,out);
    if (!extended) return;
    category.put(m,cls);
    m.write(n,name.length());
    if (cn) m.write(cn,category.length());
    if (const auto stamp = call.arg(7)) m.write(stamp,child->modified);
}

void copy_value(const Value& value, bool wide, Memory& m, Va type, Va data, Va bytes) {
    if (data && !bytes) throw FileError(87,"missing registry data capacity");
    const auto capacity = data ? m.read<Dword>(bytes) : 0;
    if (type) m.write(type,value.type);
    if (!bytes) return;
    const bool convert = !wide && string_type(value.type);
    const Bytes converted = convert ? to_narrow(value.data) : Bytes{};
    const auto& contents = convert ? converted : value.data;
    m.write(bytes,Dword(contents.size()));
    if (data && !contents.empty()) {
        if (capacity < contents.size()) throw FileError(234,"insufficient value buffer");
        m.write(data,contents.data(),contents.size());
    }
}

void enum_value(const Store& store, const OpenKey& base, bool wide, Call& call) {
    base.require(query_value);
    auto& m = call.memory;
    const auto out = call.arg(2), n = call.arg(3), data = call.arg(6), bytes = call.arg(7);
    if (!out || !n || call.arg(4) || (data && !bytes))
        throw FileError(87,"invalid value enumeration arguments");
    const auto& values = store.keys.at(base.path).values;
    const auto index = Dword(call.arg(1));
    if (index >= values.size()) throw FileError(259,"no more values");
    const auto& value = std::next(values.begin(),index)->second;
    const EncodedName name(value.name,wide);
    if (m.read<Dword>(n) <= name.length()) throw FileError(234,"insufficient value name buffer");
    name.put(m,out);
    m.write(n,name.length());
    copy_value(value,wide,m,call.arg(5),data,bytes);
}

} // namespace

struct Registry::Impl {
    Files& files;
    std::mutex mutex;
    std::map<Va, OpenKey> handles;
    Va next{first_handle};

    Expand expand;
    Impl(Files& files, Expand fn) : files(files), expand(std::move(fn)) {}

    struct Watch {
        Va token, teb;
        Dword filter;
        bool subtree;
        OpenKey key;
        Revision baseline;
        Event signal;
        bool done{};
        unsigned error{};

        bool changed(const Store& store) const {
            const auto it = store.keys.find(key.path);
            if (it==store.keys.end() || it->second.id!=key.id) return true;
            const auto& now = subtree ? it->second.tree : it->second.local;
            return ((filter & change_name) && baseline.names!=now.names) ||
                   ((filter & last_set) && baseline.values!=now.values);
        }
    };

    using Watches = std::list<std::shared_ptr<Watch>>;
    Watches pending;
    struct WatchOptions { Dword filter; bool subtree; };
    std::map<Va,WatchOptions> options;
    Events events;
    bool stopping{};
    std::condition_variable changed;
    std::unique_ptr<Files::StateWatch> watcher;
    std::thread monitor;
    std::size_t snapshots{};

    ~Impl() {
        stop();
        if (monitor.joinable()) monitor.join();
    }

    // Finish one-shot registrations under the registry mutex but deliver
    // events outside it, without nesting registry and wait-object locks.
    void finish(Watches& ready, auto&& matches, unsigned error=0) {
        for (auto it=pending.begin(); it!=pending.end();) {
            auto& w = **it;
            if (!matches(w)) { ++it; continue; }
            w.done = true;
            w.error = error;
            ready.splice(ready.end(),pending,it++);
        }
        if (!ready.empty()) {
            changed.notify_all();
            if (pending.empty() && watcher) watcher->interrupt();
        }
    }

    static void deliver(Watches& ready) {
        for (auto& w : ready) if (w->signal) w->signal();
    }

    void stop() {
        Watches ready;
        {
            std::lock_guard lock(mutex);
            if (stopping) return;
            stopping = true;
            finish(ready,[](const Watch&) { return true; },995);
            changed.notify_all();
        }
        deliver(ready);
    }

    void observe() {
        std::unique_lock lock(mutex);
        while (!stopping) {
            if (pending.empty()) {
                watcher.reset();
                changed.wait(lock,[&] { return stopping || !pending.empty(); });
                continue;
            }
            Watches ready;
            unsigned error{};
            try {
                lock.unlock();
                const bool activity = watcher->wait();
                lock.lock();
                if (!activity || stopping || pending.empty()) continue;
                files.update_state("registry-v1",state_limit,[&](Bytes& bytes) {
                    ++snapshots;
                    const Store store(bytes);
                    finish(ready,[&](const Watch& w) { return w.changed(store); });
                    return false;
                });
            } catch (const FileError& failure) { error = failure.code; }
              catch (const std::bad_alloc&) { error = 8; }
            if (!lock.owns_lock()) lock.lock();
            if (error) {
                finish(ready,[](const Watch&) { return true; },error);
                watcher.reset();
            }
            lock.unlock();
            deliver(ready);
            lock.lock();
        }
        watcher.reset();
    }

    void notify(Call& call, Va teb) {
        const auto token = call.arg(0);
        const bool subtree = Dword(call.arg(1))!=0, async = Dword(call.arg(4))!=0;
        const auto filter = Dword(call.arg(2));
        if (!(filter & 15) || (filter & ~(thread_agnostic|15u)))
            throw FileError(87,"invalid registry notification filter");
        std::unique_lock lock(mutex);
        if (stopping) throw FileError(995,"registry stopping");
        if (pending.size()>=4096) throw FileError(8,"registry notification limit");
        // Arm before taking the snapshot. A concurrent prefix writer either
        // contributes to the baseline or wakes the monitor after the commit.
        auto first = watcher ? nullptr : std::make_unique<Files::StateWatch>(files);
        auto w = std::make_shared<Watch>();
        w->token = token;
        w->teb = teb;
        w->filter = filter;
        w->subtree = subtree;
        // Windows keeps the first parameters until the key is closed.
        // A later call can rearm a one-shot event but cannot retarget it.
        if (const auto it=options.find(token); it!=options.end()) {
            w->filter = it->second.filter;
            w->subtree = it->second.subtree;
        }
        files.update_state("registry-v1",state_limit,[&](Bytes& bytes) {
            const Store store(bytes);
            w->key = lookup(store,token);
            w->key.require(key_notify);
            const auto& key = store.keys.at(w->key.path);
            w->baseline = w->subtree ? key.tree : key.local;
            return false;
        });
        if (async) {
            if (events) w->signal = events(call.arg(3));
            if (!w->signal) throw FileError(6,"invalid registry event");
        }
        if (!monitor.joinable()) {
            try { monitor = std::thread([this] { observe(); }); }
            catch (const std::system_error&) { throw FileError(8,"registry watcher thread"); }
        }
        Watches registration{w};
        options.try_emplace(token,WatchOptions{filter,subtree});
        pending.splice(pending.end(),registration);
        if (first) watcher = std::move(first);
        changed.notify_all();
        if (!async) {
            changed.wait(lock,[&] { return w->done; });
            if (w->error) throw FileError(w->error,"registry wait interrupted");
        }
    }

    // RegGetValue validates types and terminates strings even when a writer
    // stored an unterminated value. RegQueryValueEx still returns raw bytes.
    void get_value(const Store& store, const OpenKey& key, const std::u16string& name,
                   Dword flags, bool wide, Call& call) const {
        key.require(query_value);
        const auto& values = store.keys.at(key.path).values;
        auto found = values.find(fold_case(name));
        if (found == values.end()) throw FileError(2, "value missing");
        auto [type,data,display] = found->second;
        if (string_type(type)) {
            if (data.size() % 2) throw FileError(13, "odd UTF-16 registry byte length");
            std::u16string text(data.size()/2, 0);
            if (!data.empty()) std::memcpy(text.data(),data.data(),data.size());
            if (type == 2 && !(flags & 0x10000000)) {
                if (!expand) throw FileError(50, "environment unavailable");
                text = expand(std::u16string_view(text).substr(0,text.find(u'\0')));
                type = 1;
            }
            if (text.empty() || text.back()) text += u'\0';
            if (type == 7 && (text.size() < 2 || text[text.size()-2])) text += u'\0';
            const auto view = std::as_bytes(std::span(text));
            data.assign(view.begin(),view.end());
            if (!wide) data = to_narrow(data);
        }
        auto& m = call.memory;
        const auto output = call.arg(5), size = call.arg(6);
        const auto capacity = output ? m.read<Dword>(size) : 0;
        if (call.arg(4)) m.write(call.arg(4),type);
        if (size) m.write(size,Dword(data.size()));
        const auto types = flags & 0xffff;
        constexpr Dword masks[]{1,2,4,8,16,0,0,32,0,0,0,64};
        if (types && types != 0xffff && (type >= std::size(masks) || !(masks[type] & types)))
            throw FileError(1630, "registry type restriction");
        if (type == 3 && ((types == 0x18 && data.size() != 4) || (types == 0x48 && data.size() != 8)))
            throw FileError(1629, "binary registry value width");
        if (output && !data.empty()) {
            if (capacity < data.size()) throw FileError(234, "insufficient value buffer");
            m.write(output,data.data(),data.size());
        }
    }

    OpenKey lookup(const Store& store, Va handle) const {
        if (auto root = predefined(handle); !root.empty()) {
            std::u16string path(root);
            return {path, store.keys.at(path).id, all_access};
        }
        auto it = handles.find(handle);
        if (it == handles.end()) throw FileError(6, "invalid registry handle");
        const auto& ref = it->second;
        auto key = store.keys.find(ref.path);
        if (key == store.keys.end() || key->second.id != ref.id) throw FileError(1018, "key deleted");
        return ref;
    }

    Va allocate() {
        if (handles.size() >= handle_limit - first_handle) throw FileError(4, "registry handle table full");
        for (;;) {
            auto value = next++;
            if (next == handle_limit) next = first_handle;
            if (!handles.contains(value)) return value;
        }
    }

    void invoke(std::string_view op, bool wide, Call& call, Va teb) {
        if (op=="RegNotifyChangeKeyValue") return notify(call,teb);
        Watches ready;
        std::unique_lock lock(mutex);
        auto h = call.arg(0);
        if (op == "RegCloseKey") {
            if (predefined(h).empty() && !handles.erase(h)) throw FileError(6, "invalid registry handle");
            options.erase(h);
            finish(ready,[&](const Watch& w) { return w.token==h; });
            lock.unlock();
            deliver(ready);
            return;
        }
        auto& m = call.memory;
        auto arg = [&](unsigned i) { return call.arg(i); };
        auto dword = [&](unsigned i) { return static_cast<Dword>(call.arg(i)); };
        auto text = [&](unsigned i) {
            if (!arg(i)) return std::u16string{};
            try { return wide ? call.wide(arg(i)) : utf16(call.narrow(arg(i))); }
            catch (const MemoryFault&) { throw; }
            catch (const FileError&) { throw; }
            catch (const std::runtime_error&) { throw FileError(87,"unterminated registry string"); }
        };

        // Defer handle publication until durable storage succeeds.
        std::optional<OpenKey> opened;
        Va token{}, result{}, disposition{};
        Dword action{};
        std::optional<Store> committed;
        files.update_state("registry-v1", state_limit, [&](Bytes& bytes) {
            Store store(bytes);
            auto base = lookup(store, h);
            if (op == "RegFlushKey") return false; // every update already commits synchronously
            if (op == "RegQueryInfoKey") {
                query_info(store,base,wide,call);
                return false;
            }
            if (op == "RegEnumKey" || op == "RegEnumKeyEx") {
                enum_key(store,base,wide,op.ends_with("Ex"),call);
                return false;
            }
            if (op == "RegEnumValue") {
                enum_value(store,base,wide,call);
                return false;
            }
            auto subkey = text(1);
            if (op == "RegGetValue") {
                const auto flags = dword(3);
                if ((flags & ~0x3003ffffu) || (flags & 0x30000) == 0x30000 || (arg(5) && !arg(6)))
                    throw FileError(87, "invalid RegGetValue parameters");
                if (!subkey.empty() && (flags & 0x20000)) throw FileError(50, "WOW64 view unavailable");
                auto name = text(2);
                if (name.size() > 16383) throw FileError(87, "registry value name too long");
                if (!subkey.empty()) base = store.open(base,subkey,query_value,false).first;
                get_value(store,base,name,flags,wide,call);
                return false;
            }
            if (op == "RegSetValue" || op == "RegQueryValue") {
                // Legacy calls name a subkey, not a value. RegSetValue only
                // accepts a NUL-terminated REG_SZ and deliberately ignores cbData.
                const bool set = op == "RegSetValue";
                base.require(set ? set_value : query_value);
                if (set && (dword(2) != 1 || !arg(3))) throw FileError(87,"invalid default value");
                if (!subkey.empty()) base = store.open(base,subkey,base.rights,set).first;
                auto& key = store.keys.at(base.path);
                if (!set) {
                    if (arg(2) && !arg(3)) throw FileError(87,"missing default value capacity");
                    const auto it = key.values.find(u"");
                    if (it == key.values.end()) throw FileError(2,"default value missing");
                    copy_value(it->second,wide,m,0,arg(2),arg(3));
                    return false;
                }
                const auto value = text(3);
                const auto bytes = std::as_bytes(std::span(value.c_str(),value.size()+1));
                key.values[u""] = Value{1,{bytes.begin(),bytes.end()},{}};
                store.change(base.path,last_set);
            } else if (op.starts_with("RegOpenKey") || op.starts_with("RegCreateKey")) {
                const bool create = op.starts_with("RegCreateKey");
                const bool ex = op.ends_with("Ex");
                if (ex && dword(2)) throw FileError(87, "invalid registry options");
                if (create && ex && dword(4)) throw FileError(50, "unsupported key creation flags");
                auto rights = ex ? dword(create ? 5 : 3) : all_access;
                if ((rights & 0x300) == 0x300) throw FileError(87, "conflicting registry views");
                if (rights & 0x200) throw FileError(50, "WOW64 registry view unavailable");
                if (rights & 0x10000000) rights |= all_access;
                if (rights & 0x80000000u) rights |= 0x20019;
                if (rights & 0x40000000u) rights |= 0x20006;
                result = arg(ex ? (create ? 7 : 4) : 2);
                disposition = create && ex ? arg(8) : 0;
                writable(m, result, sizeof(Va));
                if (disposition) writable(m, disposition, sizeof(Dword));
                const auto [key, created] = store.open(base, subkey, rights, create,
                                                        create && ex ? text(3) : std::u16string{});
                action = created ? 1 : 2;
                if (!create && subkey.empty() && !predefined(h).empty()) token = h;
                else {
                    token = allocate();
                    opened = key;
                }
                if (!created) return false;
            } else if (op == "RegDeleteTree" || op == "RegDeleteKey" || op == "RegDeleteKeyEx") {
                if (op == "RegDeleteKeyEx" && (dword(3) || (dword(2) & ~0x100u)))
                    throw FileError(87, "invalid deletion options");
                if (op == "RegDeleteTree") base.require(set_value);
                store.remove(base, subkey, op == "RegDeleteTree");
            } else {
                if (subkey.size() > 16383) throw FileError(87, "registry value name too long");
                auto name = fold_case(subkey);
                auto& values = store.keys.at(base.path).values;
                if (op == "RegDeleteValue") {
                    base.require(set_value);
                    if (!values.erase(name)) throw FileError(2, "value missing");
                } else if (op == "RegSetValueEx") {
                    base.require(set_value);
                    if (dword(2)) throw FileError(87, "reserved parameter");
                    const auto type = dword(3), size = dword(5);
                    if (size > state_limit) throw FileError(8, "registry value too large");
                    Bytes data(size);
                    if (size) m.read(arg(4), data.data(), size);
                    if (!wide && string_type(type)) data = to_wide(data);
                    auto [it, inserted] = values.try_emplace(std::move(name));
                    if (inserted) it->second.name = subkey;
                    it->second.type = type;
                    it->second.data = std::move(data);
                } else {
                    base.require(query_value);
                    if (arg(2) || (arg(4) && !arg(5))) throw FileError(87, "invalid query parameters");
                    auto found = values.find(name);
                    if (found == values.end()) throw FileError(2, "value missing");
                    copy_value(found->second,wide,m,arg(3),arg(4),arg(5));
                    return false;
                }
                store.change(base.path,last_set);
            }
            store.publish(bytes);
            if (!pending.empty()) committed.emplace(std::move(store));
            return true;
        });
        if (result) {
            if (opened) handles.emplace(token, std::move(*opened));
            m.write(result, token);
            if (disposition) m.write(disposition, action);
        }
        if (committed) finish(ready,[&](const Watch& w) { return w.changed(*committed); });
        lock.unlock();
        deliver(ready);
    }
};

namespace {

// Windows exposes the delayed operations as an ordered REG_MULTI_SZ. An
// empty destination means delete. These pairs live only in the virtual HKLM
// owned by this prefix, never in the settings of the machine running it.
constexpr auto session_path = u"system\\currentcontrolset\\control\\session manager";
constexpr auto pending_name = u"pendingfilerenameoperations";
constexpr std::u16string_view nt_path = u"\\??\\";

struct PendingMove {
    std::u16string from, to;
    bool replace;
};

[[noreturn]] void malformed_move() { throw FileError(13,"invalid pending file operation"); }

void canonical(Files& files, std::u16string_view path) {
    // A forged registry value cannot supply a relative, device or network
    // path. Re-resolve every path before applying any item in the batch.
    if (!path.starts_with(u"C:\\") || path.size() <= 3 || files.absolute(path) != path) malformed_move();
    (void)utf8(path);
}

std::vector<PendingMove> decode_moves(Files& files, const Value& value) {
    if (value.type != 7 || value.data.size() < 4 || (value.data.size() & 1)) malformed_move();
    std::u16string text(value.data.size()/2,0);
    std::memcpy(text.data(),value.data.data(),value.data.size());
    std::u16string_view rest(text);
    if (rest.size() == 2 && !rest.front() && !rest.back()) return {};
    auto next = [&] {
        const auto n = rest.find(u'\0');
        if (n == rest.npos || n > 32767 + nt_path.size() + 1) malformed_move();
        const auto part = rest.substr(0,n);
        rest.remove_prefix(n+1);
        return part;
    };
    auto decode = [&](std::u16string_view part) {
        if (part.starts_with(nt_path)) part.remove_prefix(nt_path.size());
        std::u16string path(part);
        if (path.starts_with(u"c:")) path.front() = u'C';
        canonical(files,path);
        return path;
    };
    std::vector<PendingMove> moves;
    while (!rest.empty() && rest.front()) {
        auto source = decode(next());
        auto target = next();
        const bool replace = target.starts_with(u'!');
        if (replace) target.remove_prefix(1);
        if (replace && target.empty()) malformed_move();
        auto destination = target.empty() ? std::u16string{} : decode(target);
        moves.push_back({std::move(source),std::move(destination),replace});
    }
    // A final empty destination may itself supply the second NUL.
    if (rest.empty() && !moves.empty() && moves.back().to.empty()) return moves;
    if (rest.size() != 1 || rest.front()) malformed_move();
    return moves;
}

Value encode_moves(const std::vector<PendingMove>& moves) {
    std::u16string list;
    for (const auto& move : moves) {
        list.append(nt_path).append(move.from).push_back(0);
        if (!move.to.empty()) {
            if (move.replace) list.push_back(u'!');
            list.append(nt_path).append(move.to);
        }
        list.push_back(0);
    }
    list.push_back(0);
    const auto data = std::as_bytes(std::span(list));
    return {7,{data.begin(),data.end()},u"PendingFileRenameOperations"};
}

} // namespace

void Files::defer_move(std::u16string_view from, std::u16string_view to, bool replace) {
    const auto cwd = resolve(current_directory(),{});
    auto prepare = [&](std::u16string_view input) {
        auto path = full_name(resolve(input,cwd));
        if (path.size() <= 3) throw FileError(5,"cannot schedule drive root");
        canonical(*this,path);
        // Missing paths may be created by an earlier scheduled operation.
        // Reject links already present, and check again at replay time.
        try { (void)info(path); }
        catch (const FileError& e) { if (e.code != 2 && e.code != 3) throw; }
        return path;
    };
    PendingMove move{prepare(from),to.empty() ? std::u16string{} : prepare(to),replace};
    update_state("registry-v1",state_limit,[&](Bytes& bytes) {
        Store store(bytes);
        const OpenKey machine{u"hklm",store.keys.at(u"hklm").id,all_access};
        auto key = store.open(machine,session_path,all_access,true).first;
        auto& values = store.keys.at(key.path).values;
        std::vector<PendingMove> moves;
        if (const auto it = values.find(pending_name); it != values.end())
            moves = decode_moves(*this,it->second);
        moves.push_back(std::move(move));
        values[pending_name] = encode_moves(moves);
        store.change(key.path,last_set);
        store.publish(bytes);
        return true;
    });
}

PendingMoves Files::apply_pending_moves() {
    PendingMoves result;
    update_state("registry-v1",state_limit,[&](Bytes& bytes) {
        Store store(bytes);
        const auto key = store.keys.find(std::u16string(u"hklm\\") + session_path);
        if (key == store.keys.end()) return false;
        auto& values = key->second.values;
        const auto pending = values.find(pending_name);
        if (pending == values.end()) return false;
        auto moves = decode_moves(*this,pending->second);
        std::vector<PendingMove> retry;
        for (auto& item : moves) {
            bool lookup = true;
            try {
                const auto source = info(item.from);
                lookup = false;
                if (item.to.empty()) remove(item.from,(source.attributes & 0x10) != 0);
                else move(item.from,item.to,item.replace);
                ++result.applied;
            } catch (const FileError& e) {
                // Missing sources also cover a replay after an interruption
                // between the file operation and publication of the registry.
                if (lookup && (e.code == 2 || e.code == 3)) {
                    ++result.missing;
                    continue;
                }
                if (!result.first_error) result.first_error = e.code;
                ++result.failed;
                retry.push_back(std::move(item));
            }
        }
        if (retry.size() == moves.size() && !retry.empty()) return false;
        if (retry.empty()) values.erase(pending);
        else pending->second = encode_moves(retry);
        store.change(key->first,last_set);
        store.publish(bytes);
        return true;
    });
    return result;
}

Registry::Registry(Files& files, Expand expand) : impl_(std::make_unique<Impl>(files,std::move(expand))) {}
Registry::~Registry() = default;

std::optional<std::u16string> Registry::class_string(
    std::u16string_view key, std::u16string_view value, bool user) const {
    const auto path = fold_case(key), name = fold_case(value);
    std::optional<std::u16string> result;
    bool expand = false;
    impl_->files.update_state("registry-v1", state_limit, [&](Bytes& bytes) {
        const Store store(bytes);
        constexpr std::u16string_view sources[]{
            u"hkcu\\software\\classes\\", u"hkcr\\", u"hklm\\software\\classes\\"
        };
        for (unsigned i = user ? 0 : 1; i < std::size(sources); ++i) {
            const auto cls = store.keys.find(std::u16string(sources[i]) + path);
            if (cls == store.keys.end()) continue;
            const auto it = cls->second.values.find(name);
            if (it == cls->second.values.end()) continue;
            const auto& [type,data,display] = it->second;
            if ((type!=1 && type!=2) || data.empty() || (data.size() & 1) || data.size()>65536)
                break;
            std::u16string text(data.size()/2,0);
            std::memcpy(text.data(),data.data(),data.size());
            result = text.substr(0,text.find(u'\0'));
            expand = type == 2;
            break;
        }
        return false;
    });
    if (expand && impl_->expand) return impl_->expand(*result);
    return result;
}

std::u16string Registry::key_path(Va handle) const {
    std::lock_guard lock(impl_->mutex);
    std::u16string result;
    impl_->files.update_state("registry-v1",state_limit,[&](Bytes& bytes) {
        const Store store(bytes);
        const auto key = impl_->lookup(store,handle);
        // Keys are found by folded paths but keep the spelling of their names.
        const auto root = key.path.substr(0,key.path.find(u'\\'));
        result = root == u"hklm" ? u"\\REGISTRY\\MACHINE" : root == u"hku" ? u"\\REGISTRY\\USER" :
                 root == u"hkcr" ? u"\\REGISTRY\\MACHINE\\SOFTWARE\\Classes" :
                 root == u"hkcc" ? u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Hardware Profiles\\Current" :
                 u"\\REGISTRY\\USER\\" + sids::user_text();
        for (auto at = root.size(); at < key.path.size();) {
            at = std::min(key.path.find(u'\\',at+1),key.path.size());
            result += u'\\' + store.keys.at(key.path.substr(0,at)).name;
        }
        return false;
    });
    return result;
}

bool Registry::owns_handle(Va token) { return token>=first_handle && token<handle_limit; }
bool Registry::supports(std::string_view name) {
    return !operation(name).empty() || name == "RegOpenCurrentUser";
}

void Registry::bind_events(Events events) {
    std::lock_guard lock(impl_->mutex);
    impl_->events = std::move(events);
}

void Registry::thread_exit(Va teb) {
    Impl::Watches ready;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->finish(ready,[&](const Impl::Watch& w) {
            return w.teb==teb && !(w.filter & thread_agnostic);
        });
    }
    Impl::deliver(ready);
}

void Registry::request_stop() { impl_->stop(); }

Registry::WatchStats Registry::watch_stats() const {
    std::lock_guard lock(impl_->mutex);
    return {impl_->pending.size(),impl_->snapshots,bool(impl_->watcher)};
}

std::optional<Va> Registry::dispatch(std::string_view name, Call& call, Va teb) {
    if (name == "RegOpenCurrentUser") {
        // The guest thread always runs as the one interactive user, so this
        // opens HKEY_CURRENT_USER with the requested access.
        const std::array<Va,5> args{0x80000001u,0,0,call.arg(0),call.arg(1)};
        Call proxy(call.memory,args);
        return dispatch("RegOpenKeyExW",proxy,teb);
    }
    auto op = operation(name);
    if (op.empty()) return std::nullopt;
    Va output = 0;
    Dword capacity = 0;
    unsigned status;
    try {
        if (op == "RegGetValue" && (call.arg(3) & 0x20000000) && call.arg(5) && call.arg(6)) {
            output = call.arg(5);
            capacity = call.memory.read<Dword>(call.arg(6));
        }
        impl_->invoke(op, name.ends_with('W'), call, teb);
        return 0;
    } catch (const FileError& e) {
        status = e.code;
    } catch (const MemoryFault&) {
        status = 998;
    } catch (const std::bad_alloc&) {
        status = 8;
    }
    if (capacity) {
        try {
            // Zero the caller's original capacity, even if pcbData now
            // reports a larger required size.
            writable(call.memory,output,capacity);
            constexpr std::array<std::byte,page_size> zeros{};
            for (Va at = 0; at < capacity; at += zeros.size())
                call.memory.write(output+at,zeros.data(),std::min<Va>(zeros.size(),capacity-at));
        } catch (const FileError&) { return 998; }
          catch (const MemoryFault&) { return 998; }
    }
    return status;
}

} // namespace transmute::win64
