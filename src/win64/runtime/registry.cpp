#include "win64/runtime/registry.hpp"
#include "win64/runtime/registry_defaults.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/sids.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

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
constexpr Dword counted_format = 0x33475254; // TRG3 adds notification counters
constexpr Dword volatile_format = 0x34475254; // TRG4 adds volatile keys and the boot they belong to
constexpr Dword zoned_format = 0x35475254; // TRG5 has the layout of TRG4 and the time zones in its defaults
constexpr Dword format = 0x36475254; // TRG6 has the media types too
constexpr Dword wow64_64 = 0x100, wow64_32 = 0x200;
constexpr Dword option_volatile = 1, option_backup = 4;
constexpr Dword key_notify = 16, change_name = 1, last_set = 4, thread_agnostic = 0x10000000;
inline void cpu_relax() noexcept {
#if defined(__aarch64__)
    __builtin_arm_isb(15);
#elif defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#endif
}

template<std::size_t StripeCount>
class StripedRWLockN {
    static_assert((StripeCount & (StripeCount - 1)) == 0);
    struct alignas(128) Stripe { std::atomic<std::uint32_t> readers{0}; };
    std::array<Stripe, StripeCount> stripes_{};
    alignas(128) std::atomic<bool> writer_active_{false};
    std::atomic<bool> writer_waiting_{false};
    std::mutex writer_mutex_;
    std::mutex wait_mutex_;
    std::condition_variable reader_cv_;
    std::condition_variable drain_cv_;

    static std::size_t own_stripe() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t slot = next.fetch_add(1, std::memory_order_relaxed) & (StripeCount - 1);
        return slot;
    }
    [[gnu::noinline]] void wait_for_writer() {
        std::unique_lock lk(wait_mutex_);
        reader_cv_.wait(lk, [&] { return !writer_active_.load(std::memory_order_acquire); });
    }
    [[gnu::noinline]] void wake_writer() {
        std::lock_guard lk(wait_mutex_);
        drain_cv_.notify_one();
    }

public:
    std::size_t lock_shared() {
        const auto idx = own_stripe();
        auto& s = stripes_[idx];
        for (;;) {
            if (writer_active_.load(std::memory_order_acquire)) { wait_for_writer(); continue; }
            s.readers.fetch_add(1, std::memory_order_seq_cst);
            if (!writer_active_.load(std::memory_order_seq_cst)) return idx;
            if (s.readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
            wait_for_writer();
        }
    }
    void unlock_shared(std::size_t idx) {
        if (stripes_[idx].readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
            writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
    }
    void lock() {
        writer_mutex_.lock();
        writer_active_.store(true, std::memory_order_seq_cst);
        for (auto& s : stripes_) {
            if (s.readers.load(std::memory_order_seq_cst) == 0) continue;
            for (unsigned spin = 0; spin < 200; ++spin) {
                if (s.readers.load(std::memory_order_acquire) == 0) break;
                cpu_relax();
            }
            if (s.readers.load(std::memory_order_acquire) != 0) {
                std::unique_lock lk(wait_mutex_);
                writer_waiting_.store(true, std::memory_order_seq_cst);
                drain_cv_.wait(lk, [&] { return s.readers.load(std::memory_order_seq_cst) == 0; });
                writer_waiting_.store(false, std::memory_order_relaxed);
            }
        }
    }
    void unlock() {
        {
            std::lock_guard lk(wait_mutex_);
            writer_active_.store(false, std::memory_order_release);
        }
        reader_cv_.notify_all();
        writer_mutex_.unlock();
    }
    struct ReadGuard {
        StripedRWLockN& lock;
        std::size_t stripe;
        explicit ReadGuard(StripedRWLockN& l) : lock(l), stripe(l.lock_shared()) {}
        ~ReadGuard() { lock.unlock_shared(stripe); }
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
    };
    struct WriteGuard {
        StripedRWLockN& lock;
        explicit WriteGuard(StripedRWLockN& l) : lock(l) { lock.lock(); }
        ~WriteGuard() { lock.unlock(); }
        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;
    };
};
using StripedRWLock = StripedRWLockN<32>;

std::string_view operation(std::string_view name) {
    if (name.size() < 11 || !name.starts_with("Reg")) return {};
    if (name == "RegCloseKey" || name == "RegFlushKey" || name == "RegNotifyChangeKeyValue" ||
        name == "RegRenameKey") return name;
    if (!name.ends_with('A') && !name.ends_with('W')) return {};
    name.remove_suffix(1);
    switch (name.size()) {
    case 10:
        if (name == "RegOpenKey" || name == "RegEnumKey") return name;
        return {};
    case 11:
        if (name == "RegGetValue" || name == "RegSetValue" || name == "RegCopyTree") return name;
        return {};
    case 12:
        if (name == "RegOpenKeyEx" || name == "RegCreateKey" || name == "RegEnumKeyEx" ||
            name == "RegEnumValue" || name == "RegDeleteKey") return name;
        return {};
    case 13:
        if (name == "RegSetValueEx" || name == "RegQueryValue" || name == "RegDeleteTree") return name;
        return {};
    case 14:
        if (name == "RegCreateKeyEx" || name == "RegDeleteValue" || name == "RegDeleteKeyEx" ||
            name == "RegSetKeyValue") return name;
        return {};
    case 15:
        if (name == "RegQueryValueEx" || name == "RegQueryInfoKey") return name;
        return {};
    case 17:
        if (name == "RegDeleteKeyValue") return name;
        return {};
    default:
        return {};
    }
}

constexpr std::u16string_view roots[]{u"hkcr", u"hkcu", u"hklm", u"hku", u"", u"hkcc"};

unsigned predefined_index(Va handle) noexcept {
    const auto n = static_cast<Dword>(handle) - 0x80000000u; // Windows ignores the upper half
    return n < std::size(roots) && !roots[n].empty() ? n : static_cast<unsigned>(std::size(roots));
}

bool is_ascii_wide(const char16_t* data, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        std::uint64_t w;
        std::memcpy(&w, data + i, 8);
        if (w & 0xff80ff80ff80ff80ULL) return false;
    }
    for (; i < n; ++i) if (data[i] >= 0x80) return false;
    return true;
}

bool is_ascii_narrow(const char* data, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, data + i, 8);
        if (w & 0x8080808080808080ULL) return false;
    }
    for (; i < n; ++i) if (static_cast<unsigned char>(data[i]) >= 0x80) return false;
    return true;
}

bool is_ascii_utf16_bytes(std::span<const std::byte> data) noexcept {
    const auto* p = data.data();
    const auto n = data.size();
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        if (w & 0xff80ff80ff80ff80ULL) return false;
    }
    for (; i + 2 <= n; i += 2) {
        std::uint16_t u;
        std::memcpy(&u, p + i, 2);
        if (u >= 0x80) return false;
    }
    return true;
}

struct ViewHash {
    using is_transparent = void;
    std::size_t operator()(std::u16string_view s) const noexcept {
        std::uint64_t h = 0xcbf29ce484222325ULL;
        for (const char16_t ch : s) {
            h ^= static_cast<std::uint64_t>(ch);
            h *= 0x100000001b3ULL;
        }
        return static_cast<std::size_t>(h);
    }
};

struct StackText {
    std::array<char16_t, 256> stack;
    std::u16string heap;
    const char16_t* data{};
    std::size_t size{};
    bool ascii{true};

    std::u16string_view view() const noexcept { return {data, size}; }
    bool empty() const noexcept { return size == 0; }

    void read(Call& call, unsigned i, bool wide) {
        const auto ptr = call.arg(i);
        if (!ptr) {
            data = nullptr;
            size = 0;
            ascii = true;
            return;
        }
        auto& m = call.memory;
        try {
            if (wide) {
                const auto left = (page_size - ptr % page_size) / sizeof(char16_t);
                const auto limit = std::min<std::size_t>(stack.size(), left);
                std::size_t off = 0;
                while (off < limit) {
                    const auto chunk = std::min<std::size_t>(off == 0 ? 128 : limit - off, limit - off);
                    m.read(ptr + off * sizeof(char16_t), stack.data() + off, chunk * sizeof(char16_t));
                    if (const auto* end = std::char_traits<char16_t>::find(stack.data() + off, chunk, char16_t{})) {
                        size = static_cast<std::size_t>(end - stack.data());
                        data = stack.data();
                        ascii = is_ascii_wide(data, size);
                        return;
                    }
                    off += chunk;
                }
                heap = call.wide(ptr);
                data = heap.data();
                size = heap.size();
                ascii = is_ascii_wide(data, size);
                return;
            }
            std::array<char, 256> raw;
            const auto left = page_size - ptr % page_size;
            const auto limit = std::min<std::size_t>(raw.size(), left);
            std::size_t off = 0;
            while (off < limit) {
                const auto chunk = std::min<std::size_t>(off == 0 ? 128 : limit - off, limit - off);
                m.read(ptr + off, raw.data() + off, chunk);
                if (const auto* end = std::char_traits<char>::find(raw.data() + off, chunk, '\0')) {
                    const auto n = static_cast<std::size_t>(end - raw.data());
                    if (is_ascii_narrow(raw.data(), n)) {
                        for (std::size_t k = 0; k < n; ++k) stack[k] = static_cast<unsigned char>(raw[k]);
                        data = stack.data();
                        size = n;
                        ascii = true;
                        return;
                    }
                    heap = utf16({raw.data(), n});
                    data = heap.data();
                    size = heap.size();
                    ascii = false;
                    return;
                }
                off += chunk;
            }
            heap = utf16(call.narrow(ptr));
            data = heap.data();
            size = heap.size();
            ascii = is_ascii_wide(data, size);
        } catch (const MemoryFault&) { throw; }
        catch (const FileError&) { throw; }
        catch (const std::runtime_error&) { throw FileError(87, "unterminated registry string"); }
    }

    std::u16string to_string() const { return std::u16string(view()); }
};

struct Value {
    Dword type{};
    Bytes data;
    std::u16string name;
};

// Queries own the captured spelling and can reuse its storage. Preserve
// the host's Unicode folding and normalization for all other names.
std::u16string folded_name(std::u16string name) {
    if (std::ranges::any_of(name, [](char16_t ch) { return ch >= 128; })) return fold_case(name);
    for (auto& ch : name) if (ch >= u'A' && ch <= u'Z') ch += 32;
    return name;
}

constexpr Va unix_epoch = 116444736000000000ULL;
Va file_time() {
    using Tick = std::chrono::duration<std::int64_t,std::ratio<1,10000000>>;
    auto elapsed = std::chrono::system_clock::now().time_since_epoch();
    return unix_epoch + std::chrono::duration_cast<Tick>(elapsed).count();
}

// Volatile keys live until Windows shuts down. The prefix has no such moment
// of its own, so they last as long as the host stays up.
Va boot_identity() {
    static const Va value = [] {
        char text[64]{};
        std::size_t size = sizeof text - 1;
        if (::sysctlbyname("kern.bootsessionuuid",text,&size,nullptr,0)) return Va{};
        Va hash = 0xcbf29ce484222325ULL;
        for (const char c : std::string_view(text)) hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3ULL;
        return hash;
    }();
    return value;
}

struct Revision {
    Va names{}, values{};
};

struct Key {
    Va id;
    std::u16string name, category;
    Va modified;
    Revision local, tree;
    bool temporary{}; // REG_OPTION_VOLATILE
    std::map<std::u16string, Value, std::less<>> values;

    Key(Va id, std::u16string_view name, std::u16string_view category = {}, Va time = unix_epoch)
        : id(id), name(name), category(category), modified(time) {}
};

auto find_value(const Key& key, std::u16string_view name, bool known_ascii = false) {
    if (name.size() <= 256) {
        std::array<char16_t, 256> folded;
        bool ascii = true;
        if (known_ascii) {
            for (std::size_t i = 0; i < name.size(); ++i) {
                auto ch = name[i];
                if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
                folded[i] = ch;
            }
        } else {
            for (std::size_t i = 0; i < name.size(); ++i) {
                auto ch = name[i];
                if (ch >= 128) { ascii = false; break; }
                if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
                folded[i] = ch;
            }
        }
        if (ascii) return key.values.find(std::u16string_view(folded.data(), name.size()));
    }
    return key.values.find(fold_case(name));
}

auto find_value_mut(Key& key, std::u16string_view name, bool known_ascii = false) {
    if (name.size() <= 256) {
        std::array<char16_t, 256> folded;
        bool ascii = true;
        if (known_ascii) {
            for (std::size_t i = 0; i < name.size(); ++i) {
                auto ch = name[i];
                if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
                folded[i] = ch;
            }
        } else {
            for (std::size_t i = 0; i < name.size(); ++i) {
                auto ch = name[i];
                if (ch >= 128) { ascii = false; break; }
                if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
                folded[i] = ch;
            }
        }
        if (ascii) return key.values.find(std::u16string_view(folded.data(), name.size()));
    }
    return key.values.find(fold_case(name));
}

struct OpenHandle {
    Va id{};
    Dword rights{};
};

struct OpenKey {
    std::u16string path;
    Va id;
    Dword rights;
    void require(Dword bits) const {
        if ((rights & bits) != bits) throw FileError(5, "registry access denied");
    }
};

struct KeyRef {
    const std::u16string* path{};
    Key* key{};
};

struct ResolvedKey {
    std::u16string_view path;
    Va id{};
    Dword rights{};
    Key* key{};
    void require(Dword bits) const {
        if ((rights & bits) != bits) throw FileError(5, "registry access denied");
    }
    OpenKey to_open() const { return {std::u16string(path), id, rights}; }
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
    std::map<std::u16string, Key, std::less<>> keys;
    std::unordered_map<std::u16string_view, KeyRef, ViewHash, std::equal_to<>> by_path;
    std::unordered_map<Va, KeyRef> by_id;
    std::array<KeyRef, std::size(roots)> root_refs{};

    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    void reindex() {
        by_path.clear();
        by_id.clear();
        by_path.reserve(keys.size() * 2);
        by_id.reserve(keys.size() * 2);
        root_refs.fill({});
        for (auto& [path, key] : keys) {
            const KeyRef ref{&path, &key};
            by_path.emplace(std::u16string_view(path), ref);
            by_id.emplace(key.id, ref);
        }
        for (std::size_t i = 0; i < std::size(roots); ++i) {
            if (!roots[i].empty()) root_refs[i] = find_key(roots[i]);
        }
    }

    KeyRef find_key(std::u16string_view path) const noexcept {
        const auto it = by_path.find(path);
        return it == by_path.end() ? KeyRef{} : it->second;
    }

    KeyRef find_id(Va id) const noexcept {
        const auto it = by_id.find(id);
        return it == by_id.end() ? KeyRef{} : it->second;
    }

    template<class K, class... Args>
    std::pair<decltype(keys)::iterator, bool> emplace_key(K&& path, Args&&... args) {
        auto [it, inserted] = keys.try_emplace(std::forward<K>(path), std::forward<Args>(args)...);
        if (inserted) {
            const KeyRef ref{&it->first, &it->second};
            by_path.emplace(std::u16string_view(it->first), ref);
            by_id.emplace(it->second.id, ref);
        }
        return {it, inserted};
    }

    decltype(keys)::iterator erase_key(decltype(keys)::iterator it) {
        by_path.erase(std::u16string_view(it->first));
        by_id.erase(it->second.id);
        return keys.erase(it);
    }

    explicit Store(const Bytes& bytes) {
        if (bytes.empty()) {
            for (auto root : roots) if (!root.empty()) keys.emplace(root, Key{next_id++, root});
            keys.emplace(u"hkcu\\software", Key{next_id++, u"Software"});
            keys.emplace(u"hklm\\software", Key{next_id++, u"Software"});
            reindex();
            install_defaults();
            enter_zone();
            return;
        }
        Reader r{bytes};
        const auto version = r.scalar<Dword>();
        if (version != format && version != zoned_format && version != volatile_format && version != counted_format && version != named_format && version != legacy_format) corrupt();
        next_id = r.scalar<Va>();
        const bool modern = version == format || version == zoned_format || version == volatile_format;
        const auto boot = modern ? r.scalar<Va>() : 0;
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
            if (modern) key->second.temporary = r.scalar<Dword>() & 1;
            if (modern || version == counted_format) {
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
        for (auto root : roots) if (!root.empty() && !keys.contains(root)) corrupt();
        for (const auto& [path,key] : keys) {
            const auto separator = path.rfind(u'\\');
            if (separator == path.npos) {
                if (std::ranges::find(roots,path) == std::end(roots)) corrupt();
            } else if (!keys.contains(std::u16string_view(path).substr(0,separator))) corrupt();
        }
        // A volatile key has only volatile descendants.
        if (boot != boot_identity()) std::erase_if(keys,[](const auto& item) { return item.second.temporary; });
        reindex();
        if (version != format) install_defaults();
        enter_zone();
    }

    // What Windows setup leaves behind, without replacing anything.
    void install_defaults() { install(registry_defaults(),false); }
    // The machine may be in another time zone than when the prefix was used last.
    void enter_zone() { install(local_zone_values(),true); }

    void install(const std::vector<RegistryDefault>& items, bool replace) {
        for (const auto& item : items) {
            std::u16string path;
            Key* current = nullptr;
            for (std::size_t at = 0; at < item.path.size();) {
                const auto end = std::min(item.path.find(u'\\',at),item.path.size());
                const auto leaf = std::u16string_view(item.path).substr(at,end-at);
                if (at) path += u'\\';
                path += fold_case(leaf);
                auto [it, inserted] = emplace_key(path,next_id,leaf);
                if (inserted) ++next_id;
                current = &it->second;
                at = end+1;
            }
            if (item.type == RegistryDefault::key_only || !current) continue;
            std::vector<std::byte> data(item.data.size());
            std::memcpy(data.data(),item.data.data(),data.size());
            Value value{item.type,std::move(data),item.name};
            auto& values = current->values;
            if (replace) values.insert_or_assign(fold_case(item.name),std::move(value));
            else values.try_emplace(fold_case(item.name),std::move(value));
        }
    }

    void publish(Bytes& bytes) const {
        bytes.clear();
        Writer w{bytes};
        w.scalar(format);
        w.scalar(next_id);
        w.scalar(boot_identity());
        w.scalar(Dword(keys.size()));
        for (const auto& [path, key] : keys) {
            w.name(path);
            w.scalar(key.id);
            w.name(key.name);
            w.name(key.category);
            w.scalar(key.modified);
            w.scalar(Dword(key.temporary));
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
    void change(std::u16string_view path, Dword filter) {
        auto* key = find_key(path).key;
        key->modified = file_time();
        auto bump = [&](Revision& revision) {
            if (filter & change_name) ++revision.names;
            if (filter & last_set) ++revision.values;
        };
        bump(key->local);
        for (;;) {
            bump(find_key(path).key->tree);
            const auto part = path.rfind(u'\\');
            if (part == path.npos) return;
            path = path.substr(0, part);
        }
    }

    // Enumerate immediate children only. Map order is deterministic for this
    // snapshot, but Windows does not guarantee an order between calls.
    void children(std::u16string_view base_path, auto&& visit) const {
        std::array<char16_t, 512> stack;
        std::u16string heap;
        std::u16string_view prefix;
        if (base_path.size() + 1 <= stack.size()) {
            std::memcpy(stack.data(), base_path.data(), base_path.size() * 2);
            stack[base_path.size()] = u'\\';
            prefix = {stack.data(), base_path.size() + 1};
        } else {
            heap.reserve(base_path.size() + 1);
            heap.assign(base_path);
            heap.push_back(u'\\');
            prefix = heap;
        }
        for (auto it = keys.lower_bound(prefix); it != keys.end() && it->first.starts_with(prefix); ++it) {
            if (it->first.find(u'\\',prefix.size()) == std::u16string::npos && !visit(it->second)) return;
        }
    }

    // The 32-bit view of a 64-bit registry ("Registry Keys Affected by WOW64"
    // on Microsoft Learn). HKLM\Software is redirected to its WOW6432Node
    // key, except for the shared keys below. HKLM\Software\Classes is shared
    // too, but has a WOW6432Node of its own for a few class keys.
    static bool redirected(std::u16string_view path) {
        constexpr std::u16string_view node = u"wow6432node";
        if (path == node || path.starts_with(u"wow6432node\\")) return false;
        constexpr std::u16string_view shared[]{u"classes",u"clients",u"policies",u"registeredapplications",
            u"microsoft\\com3",u"microsoft\\eventsystem",u"microsoft\\ole",u"microsoft\\rpc",
            u"microsoft\\cryptography\\calais\\current",u"microsoft\\cryptography\\calais\\readers",
            u"microsoft\\notepad\\defaultfonts",u"microsoft\\shared tools\\msinfo",
            u"microsoft\\systemcertificates",u"microsoft\\termservlicensing",u"microsoft\\transaction server",
            u"microsoft\\software\\microsoft\\shared tools\\msinfo",
            u"microsoft\\windows\\currentversion\\control panel\\cursors\\schemes",
            u"microsoft\\windows\\currentversion\\explorer\\autoplayhandlers",
            u"microsoft\\windows\\currentversion\\explorer\\driveicons",
            u"microsoft\\windows\\currentversion\\explorer\\kindmap",
            u"microsoft\\windows\\currentversion\\group policy",u"microsoft\\windows\\currentversion\\policies",
            u"microsoft\\windows\\currentversion\\previewhandlers",u"microsoft\\windows\\currentversion\\setup",
            u"microsoft\\windows\\currentversion\\telephony\\locations",
            u"microsoft\\windows nt\\currentversion\\console",u"microsoft\\windows nt\\currentversion\\fontdpi",
            u"microsoft\\windows nt\\currentversion\\fontlink",u"microsoft\\windows nt\\currentversion\\fontmapper",
            u"microsoft\\windows nt\\currentversion\\fonts",u"microsoft\\windows nt\\currentversion\\fontsubstitutes",
            u"microsoft\\windows nt\\currentversion\\gre_initialize",
            u"microsoft\\windows nt\\currentversion\\image file execution options",
            u"microsoft\\windows nt\\currentversion\\languagepack",
            u"microsoft\\windows nt\\currentversion\\networkcards",
            u"microsoft\\windows nt\\currentversion\\perflib",u"microsoft\\windows nt\\currentversion\\ports",
            u"microsoft\\windows nt\\currentversion\\print",u"microsoft\\windows nt\\currentversion\\profilelist",
            u"microsoft\\windows nt\\currentversion\\time zones"};
        return std::ranges::none_of(shared,[&](std::u16string_view key) {
            return path == key || (path.starts_with(key) && path.size() > key.size() && path[key.size()] == u'\\');
        });
    }
    // Names in both views of a path, or the path itself.
    static std::u16string view32(const std::u16string& folded) {
        constexpr std::u16string_view machine = u"hklm\\software", classes = u"hklm\\software\\classes\\";
        if (folded == machine) return folded + u"\\wow6432node";
        if (folded.starts_with(classes)) {
            const auto rest = std::u16string_view(folded).substr(classes.size());
            const auto first = rest.substr(0,rest.find(u'\\'));
            for (const auto key : {u"clsid",u"directshow",u"interface",u"media type",u"mediafoundation"})
                if (first == key) return std::u16string(classes) + u"wow6432node\\" + std::u16string(rest);
            return folded;
        }
        if (!folded.starts_with(std::u16string(machine) + u"\\")) return folded;
        const auto rest = std::u16string_view(folded).substr(machine.size()+1);
        return redirected(rest) ? std::u16string(machine) + u"\\wow6432node\\" + std::u16string(rest) : folded;
    }

    struct Opened { OpenKey key; bool created, changed; };

    enum class FastOpenKind { Fallback, Found, NotFound };
    struct FastOpenResult {
        FastOpenKind kind{FastOpenKind::Fallback};
        ResolvedKey key{};
    };

    // Zero-allocation, exception-free read-only subkey lookup for ordinary ASCII
    // non-WOW32 opens. Returns Fallback if aliases/redirection/non-ASCII need full walk.
    FastOpenResult fast_open_readonly(const ResolvedKey& base, std::u16string_view path,
                                      bool known_ascii, Dword rights) const {
        if (path.starts_with(u'\\')) {
            if (base.path != u"hkcr") throw FileError(161, "registry path starts with a separator");
            path.remove_prefix(1);
        }
        constexpr std::u16string_view alias = u"hklm\\software\\wow6432node\\classes";
        if ((rights & wow64_32) || base.path == u"hku" ||
            base.path.size() + 1 + path.size() > 32767) return {};
        if (!known_ascii && !is_ascii_wide(path.data(), path.size())) return {};
        std::array<char16_t, 512> stack;
        std::u16string heap;
        char16_t* dst = nullptr;
        const auto max_len = base.path.size() + 1 + path.size();
        if (max_len <= stack.size()) {
            dst = stack.data();
        } else {
            heap.resize(max_len);
            dst = heap.data();
        }
        std::memcpy(dst, base.path.data(), base.path.size() * 2);
        std::size_t len = base.path.size();
        unsigned component = 0;
        for (auto ch : path) {
            if (ch == u'\\') { component = 0; continue; }
            if (!component) dst[len++] = u'\\';
            if (++component > 255) throw FileError(87, "registry key component too long");
            if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
            dst[len++] = ch;
        }
        const std::u16string_view full(dst, len);
        if (full.starts_with(alias)) return {};
        const auto ref = find_key(full);
        if (!ref.key) return {FastOpenKind::NotFound, {}};
        return {FastOpenKind::Found, {*ref.path, ref.key->id, rights, ref.key}};
    }

    // Windows checks no access to the parent, neither for opening nor for
    // creating a subkey.
    Opened open(const OpenKey& base, std::u16string_view path, Dword rights, bool create,
                std::u16string_view category = {}, bool temporary = false) {
        if (path.starts_with(u'\\')) {
            if (base.path != u"hkcr") throw FileError(161,"registry path starts with a separator");
            path.remove_prefix(1);
        }
        // A stored key always has its parents. Ordinary opens need one
        // lookup of the normalized path, without building a vector of
        // component spellings or searching every ancestor. Leave aliases,
        // redirection and exceptional lengths to the full walk below.
        constexpr std::u16string_view alias = u"hklm\\software\\wow6432node\\classes";
        if (!create && !(rights & wow64_32) && base.path != u"hku" &&
            base.path.size()+1+path.size() <= 32767 &&
            is_ascii_wide(path.data(), path.size())) {
            std::u16string full;
            full.reserve(base.path.size()+1+path.size());
            full += base.path;
            unsigned component = 0;
            for (auto ch : path) {
                if (ch == u'\\') { component = 0; continue; }
                if (!component) full += u'\\';
                if (++component > 255) throw FileError(87,"registry key component too long");
                full += ch >= u'A' && ch <= u'Z' ? ch + 32 : ch;
            }
            if (!full.starts_with(alias)) {
                const auto ref = find_key(full);
                if (!ref.key) throw FileError(2,"key not found");
                return {{std::move(full),ref.key->id,rights},false,false};
            }
        }
        struct Part { std::u16string folded; std::u16string_view name; };
        std::vector<Part> parts;
        while (!path.empty()) {
            const auto separator = path.find(u'\\');
            const auto part = path.substr(0,separator);
            path.remove_prefix(separator == path.npos ? path.size() : separator + 1);
            if (part.empty()) continue; // repeated and trailing separators
            if (part.size() > 255) throw FileError(87,"registry key component too long");
            parts.push_back({fold_case(part),part});
        }
        auto full = base.path;
        std::size_t used = 0;
        // HKEY_USERS\<SID> of the guest's account is HKEY_CURRENT_USER.
        if (full == u"hku" && !parts.empty()) {
            const auto user = fold_case(sids::user_text());
            if (parts[0].folded == user) { full = u"hkcu"; used = 1; }
            else if (parts[0].folded == user + u"_classes") { full = u"hkcu\\software\\classes"; used = 1; }
        }
        // The Classes key of the 32-bit view is the node of the shared one.
        {
            auto prefix = full;
            auto i = used;
            while (prefix.size() < alias.size() && i < parts.size()) prefix += u'\\' + parts[i++].folded;
            if (prefix == alias) {
                full = u"hklm\\software\\classes";
                parts.erase(parts.begin()+std::ptrdiff_t(used),parts.begin()+std::ptrdiff_t(i));
                parts.insert(parts.begin()+std::ptrdiff_t(used),{u"wow6432node",u"WOW6432Node"});
            }
        }
        // Compare the whole path to find out where its 32-bit view branches
        // off; `extra` names the inserted key.
        bool changed = false;
        if (rights & wow64_32) {
            auto whole = full;
            for (auto i = used; i < parts.size(); ++i) whole += u'\\' + parts[i].folded;
            const auto other = view32(whole);
            if (other != whole) {
                const std::u16string node = u"wow6432node";
                // Everything up to the node is shared by both spellings.
                const auto at = other.find(u"\\" + node);
                const auto parent = other.substr(0,at);
                if (full.size() <= parent.size()) {
                    auto prefix = full;
                    auto i = used;
                    while (prefix != parent) prefix += u'\\' + parts[i++].folded;
                    parts.insert(parts.begin()+std::ptrdiff_t(i),{node,u"WOW6432Node"});
                } else { // the base is already below a redirected key
                    full = parent + u"\\" + node + full.substr(parent.size());
                    if (!find_key(full).key) {
                        if (!create) throw FileError(2,"key not found");
                        changed |= build(full);
                    }
                }
                // Windows always has these nodes.
                if (find_key(parent).key) changed |= build(parent + u"\\" + node,u"WOW6432Node");
            }
        }
        bool created = false;
        if (!find_key(full).key) {
            if (!create) throw FileError(2,"key not found");
            changed |= build(full);
        }
        for (auto i = used; i < parts.size(); ++i) {
            const auto parent = full;
            full += u'\\' + parts[i].folded;
            if (full.size() > 32767) throw FileError(206,"registry key too long");
            if (find_key(full).key) continue;
            if (!create) throw FileError(2,"key not found");
            if (!temporary && find_key(parent).key->temporary) throw FileError(1021,"child must be volatile");
            if (next_id == UINT64_MAX) throw FileError(8,"registry key ids exhausted");
            change(parent,change_name);
            auto& key = emplace_key(full,next_id++,parts[i].name,
                i + 1 == parts.size() ? category : std::u16string_view{},file_time()).first->second;
            key.temporary = temporary;
            created = changed = true;
        }
        return {{full,find_key(full).key->id,rights},created,changed};
    }

    // Create a key of the standard layout and its missing parents.
    bool build(const std::u16string& path, std::u16string_view name = {}) {
        if (find_key(path).key) return false;
        const auto slash = path.rfind(u'\\');
        const auto parent = path.substr(0,slash);
        build(parent);
        change(parent,change_name);
        emplace_key(path,next_id++,name.empty() ? std::u16string_view(path).substr(slash+1) : name,
                    std::u16string_view{},file_time());
        return true;
    }

    // Give a key another name, with everything below it. Identities stay, so
    // open handles follow (see Impl::resolve).
    void rename(const std::u16string& path, std::u16string_view name) {
        const auto slash = path.rfind(u'\\');
        if (slash == path.npos) throw FileError(5,"cannot rename a predefined key");
        if (name.empty() || name.size() > 255 || name.find(u'\\') != name.npos) throw FileError(87,"invalid registry key name");
        const auto parent = path.substr(0,slash);
        const auto target = parent + u'\\' + fold_case(name);
        if (target != path && find_key(target).key) throw FileError(5,"registry key exists");
        change(parent,change_name);
        std::vector<decltype(keys)::node_type> moved;
        const auto prefix = path + u'\\';
        for (auto it = keys.lower_bound(prefix); it != keys.end() && it->first.starts_with(prefix);) {
            by_path.erase(std::u16string_view(it->first));
            by_id.erase(it->second.id);
            moved.push_back(keys.extract(it++));
        }
        if (const auto self = keys.find(path); self != keys.end()) {
            by_path.erase(std::u16string_view(self->first));
            by_id.erase(self->second.id);
            moved.push_back(keys.extract(self));
        }
        for (auto& node : moved) {
            node.key() = target + node.key().substr(path.size());
            auto res = keys.insert(std::move(node));
            const KeyRef ref{&res.position->first, &res.position->second};
            by_path.emplace(std::u16string_view(res.position->first), ref);
            by_id.emplace(res.position->second.id, ref);
        }
        find_key(target).key->name = name;
    }

    // Copy the values and subkeys of one key into another, over what is there.
    void copy(const std::u16string& from, const std::u16string& to) {
        if (to == from || to.starts_with(from + u'\\')) throw FileError(5,"registry tree copied into itself");
        std::vector<std::pair<std::u16string,Key>> source{{to,*find_key(from).key}};
        const auto prefix = from + u'\\';
        for (auto it = keys.lower_bound(prefix); it != keys.end() && it->first.starts_with(prefix); ++it)
            source.emplace_back(to + it->first.substr(from.size()),it->second);
        for (auto& [path,key] : source) {
            if (!find_key(path).key) {
                build(path,key.name);
                auto* created = find_key(path).key;
                created->category = key.category;
                created->temporary = key.temporary;
            }
            auto& values = find_key(path).key->values;
            for (auto& [name,value] : key.values) values.insert_or_assign(name,value);
            change(path,last_set);
        }
    }

    void remove(const OpenKey& base, std::u16string_view subkey, bool tree) {
        auto key = open(base, subkey, base.rights & (wow64_32 | wow64_64), false).key;
        if (!tree && key.path.find(u'\\') == key.path.npos) throw FileError(5, "cannot delete a predefined key");
        auto prefix = key.path + u"\\";
        auto next = keys.lower_bound(prefix);
        bool removed = false;
        while (next != keys.end() && next->first.starts_with(prefix)) {
            if (!tree) throw FileError(5, "key has subkeys");
            next = erase_key(next);
            removed = true;
        }
        if (tree && subkey.empty()) {
            auto& values = find_key(key.path).key->values;
            change(key.path,(removed ? change_name : 0) | (values.empty() ? 0 : last_set));
            values.clear();
        } else {
            change(std::u16string_view(key.path).substr(0,key.path.rfind(u'\\')),change_name);
            if (const auto it = keys.find(key.path); it != keys.end()) erase_key(it);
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

void writable(Memory& memory, Va address, std::size_t size) {
    if (!address) throw FileError(998, "registry output buffer");
    memory.check_write(address,size);
}

// Name and class counts exclude the NUL and are in UTF-16 code units (W)
// or guest ACP bytes (A). Value *data* sizes always remain byte counts.
struct EncodedName {
    const std::u16string& name;
    bool wide;
    bool ascii{};
    std::string narrow;

    EncodedName(const std::u16string& s, bool wide)
        : name(s), wide(wide), ascii(!wide && is_ascii_wide(s.data(), s.size())),
          narrow(wide || ascii ? std::string{} : utf8(s)) {}
    Dword length() const { return Dword(wide || ascii ? name.size() : narrow.size()); }
    void put(Memory& memory, Va out) const {
        if (!out) return;
        if (wide) {
            memory.write(out, name.c_str(), (name.size() + 1) * sizeof(char16_t));
            return;
        }
        if (ascii) {
            const auto count = name.size() + 1;
            if (count <= 260) {
                std::array<char, 260> buf;
                for (std::size_t i = 0; i < name.size(); ++i) buf[i] = static_cast<char>(name[i]);
                buf[name.size()] = '\0';
                memory.write(out, buf.data(), count);
            } else {
                memory.check_write(out, count);
                std::array<char, 256> buf;
                for (std::size_t pos = 0; pos < name.size(); pos += buf.size()) {
                    const auto chunk = std::min(buf.size(), name.size() - pos);
                    for (std::size_t i = 0; i < chunk; ++i) buf[i] = static_cast<char>(name[pos + i]);
                    memory.write(out + pos, buf.data(), chunk);
                }
                memory.write<char>(out + name.size(), '\0');
            }
            return;
        }
        memory.write(out, narrow.c_str(), narrow.size() + 1);
    }
    void put_prefix(Memory& memory, Va out, Dword chars) const {
        if (!chars) return;
        if (ascii) {
            if (chars <= 260) {
                std::array<char, 260> buf;
                for (Dword i = 0; i < chars; ++i) buf[i] = static_cast<char>(name[i]);
                memory.write(out, buf.data(), chars);
            } else {
                std::string tmp(chars, '\0');
                for (Dword i = 0; i < chars; ++i) tmp[i] = static_cast<char>(name[i]);
                memory.write(out, tmp.data(), chars);
            }
            return;
        }
        memory.write(out, narrow.data(), chars);
    }
};

void query_info(const Store& store, const ResolvedKey& base, bool wide, Call& call) {
    base.require(query_value);
    auto& m = call.memory;
    const auto out = call.arg(1), length = call.arg(2);
    if (call.arg(3) || (out && !length)) throw FileError(87,"invalid key information arguments");
    const auto& key = *base.key;
    const EncodedName category(key.category,wide);
    const Dword room = out ? m.read<Dword>(length) : 0;
    Dword children = 0, longest = 0, longest_class = 0, value_name = 0, value_bytes = 0;
    if (call.arg(4) || call.arg(5) || call.arg(6)) {
        store.children(base.path,[&](const Key& child) {
            ++children;
            longest = std::max(longest,EncodedName(child.name,wide).length());
            longest_class = std::max(longest_class,EncodedName(child.category,wide).length());
            return true;
        });
    }
    if (call.arg(8) || call.arg(9)) {
        for (const auto& [folded,value] : key.values) {
            value_name = std::max(value_name,EncodedName(value.name,wide).length());
            value_bytes = std::max(value_bytes,Dword(value.data.size())); // as stored, even for ANSI callers
        }
    }
    // The virtual key has the minimal self-relative descriptor, without
    // owner, group or ACL offsets. Never expose a host file's security data.
    constexpr Dword descriptor_size = 20;
    const Dword info[]{children,longest,longest_class,Dword(key.values.size()),value_name,
                       value_bytes,descriptor_size};
    // A class buffer of no size only stops the class from being copied. An
    // ANSI caller gets as much of the class as fits, a wide caller nothing.
    if (length) m.write(length,!out || room > category.length() ? category.length() :
                                 !room ? 0 : wide ? category.length() : room-1);
    for (unsigned i=0; i<std::size(info); ++i) {
        if (const auto address = call.arg(4+i)) m.write(address,info[i]);
    }
    if (const auto stamp = call.arg(11)) m.write(stamp,key.modified);
    if (!out || !room) return;
    if (room <= category.length()) {
        if (!wide) {
            category.put_prefix(m, out, room - 1);
            m.write(out+room-1,char{});
        }
        throw FileError(wide ? 122 : 234,"insufficient key class buffer");
    }
    category.put(m,out);
}

void enum_key(const Store& store, const ResolvedKey& base, bool wide, bool extended, Call& call) {
    base.require(enumerate_sub_keys);
    auto& m = call.memory;
    const auto out = call.arg(2), n = call.arg(3);
    const auto cls = extended ? call.arg(5) : 0, cn = extended ? call.arg(6) : 0;
    if (!out || (extended && (!n || call.arg(4) || (cls && !cn))))
        throw FileError(87,"invalid subkey enumeration arguments");
    const Key* child = nullptr;
    auto index = Dword(call.arg(1));
    store.children(base.path,[&](const Key& key) {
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

struct NarrowValue {
    std::array<std::byte, 512> stack;
    std::string heap;

    std::span<const std::byte> view(const Value& value, bool wide) {
        if (wide || !string_type(value.type) || value.data.empty()) return value.data;
        if (value.data.size() % 2) throw FileError(13, "odd UTF-16 registry byte length");
        const auto units = value.data.size() / 2;
        if (is_ascii_utf16_bytes(value.data)) {
            if (units <= stack.size()) {
                for (std::size_t i = 0; i < units; ++i) stack[i] = value.data[i * 2];
                return {stack.data(), units};
            }
            heap.resize(units);
            for (std::size_t i = 0; i < units; ++i) heap[i] = static_cast<char>(value.data[i * 2]);
            return std::as_bytes(std::span(heap));
        }
        std::u16string text(units, 0);
        std::memcpy(text.data(), value.data.data(), value.data.size());
        heap = utf8(text);
        return std::as_bytes(std::span(heap));
    }
};

// A string that was stored without its NUL gets one when there is room, but
// the reported size does not count it.
void put_value(std::span<const std::byte> contents, Dword type, bool wide, Memory& m, Va data, Dword capacity) {
    if (!data) return;
    if (!contents.empty()) m.write(data,contents.data(),contents.size());
    const std::size_t unit = wide ? 2 : 1;
    if (!string_type(type) || contents.size() < unit || capacity < contents.size() + unit) return;
    constexpr std::byte zero[2]{};
    if (std::memcmp(contents.data() + contents.size() - unit,zero,unit)) m.write(data + contents.size(),zero,unit);
}

Dword copy_value(const Value& value, bool wide, Memory& m, Va type, Va data, Va bytes) {
    if (data && !bytes) throw FileError(87,"missing registry data capacity");
    const auto capacity = data ? m.read<Dword>(bytes) : 0;
    NarrowValue narrow;
    const auto contents = narrow.view(value, wide);
    if (type) m.write(type,value.type);
    if (bytes) m.write(bytes,Dword(contents.size()));
    if (!data) return 0;
    if (capacity < contents.size()) return 234;
    put_value(contents,value.type,wide,m,data,capacity);
    return 0;
}

void enum_value(const Store&, const ResolvedKey& base, bool wide, Call& call) {
    base.require(query_value);
    auto& m = call.memory;
    const auto out = call.arg(2), n = call.arg(3), data = call.arg(6), bytes = call.arg(7);
    if (!out || !n || call.arg(4) || (data && !bytes))
        throw FileError(87,"invalid value enumeration arguments");
    const auto& values = base.key->values;
    const auto index = Dword(call.arg(1));
    if (index >= values.size()) throw FileError(259,"no more values");
    const auto& value = std::next(values.begin(),index)->second;
    // The type and data size are reported even when the name does not fit.
    const EncodedName name(value.name,wide);
    NarrowValue narrow;
    const auto contents = narrow.view(value, wide);
    const auto room = m.read<Dword>(n), capacity = data ? m.read<Dword>(bytes) : 0;
    if (const auto type = call.arg(5)) m.write(type,value.type);
    if (bytes) m.write(bytes,Dword(contents.size()));
    if (room <= name.length()) throw FileError(234,"insufficient value name buffer");
    const bool fits = !data || capacity >= contents.size();
    if (fits || wide) {
        name.put(m,out);
        m.write(n,name.length());
    }
    if (!fits) throw FileError(234,"insufficient value buffer");
    put_value(contents,value.type,wide,m,data,capacity);
}

} // namespace

struct Registry::Impl {
    static constexpr std::size_t handle_shard_count = 16;
    static constexpr Va shard_capacity = (handle_limit - first_handle) / handle_shard_count;
    struct alignas(128) HandleShard {
        mutable StripedRWLockN<8> rwlock;
        std::unordered_map<Va, OpenHandle> map;
        Va next_slot{0};
    };

    static std::size_t own_handle_shard() noexcept {
        static std::atomic<std::size_t> next_owner{0};
        thread_local const std::size_t shard = next_owner.fetch_add(1, std::memory_order_relaxed) & (handle_shard_count - 1);
        return shard;
    }
    static std::size_t handle_shard_of(Va handle) noexcept {
        return static_cast<std::size_t>((handle - first_handle) & (handle_shard_count - 1));
    }

    Files& files;
    // Strict lock hierarchy: store_rwlock -> handle_shards[i].rwlock -> watch_mutex.
    mutable StripedRWLock store_rwlock;
    std::array<HandleShard, handle_shard_count> handle_shards;
    mutable std::mutex watch_mutex;

    Expand expand;
    Impl(Files& files, Expand fn) : files(files), expand(std::move(fn)) {}

    // store_rwlock protects the parsed store, generation metadata, and pinned
    // state directory fd. Files checks its generation under the interprocess
    // lock and returns the new identity only after publishing a replacement.
    // A failed edit or fsync must discard every partial mutation, even when
    // the file is unchanged.
    Files::StateGeneration generation;
    std::optional<Store> parsed;
    int state_dir_fd{-1};
    bool absent{};   // parsed holds the defaults, as there is no file
    bool outdated{}; // or it comes from a file of an older format
    bool unused{};   // prepare() was called, and no program has used the store since

    // Lock-free/shared-read freshness check against the pinned .transmute
    // directory: a single fstatat verifies no other process replaced, mutated,
    // or corrupted registry-v1 without acquiring the interprocess flock.
    bool store_is_fresh() const noexcept {
        if (unused || !parsed || state_dir_fd < 0) return false;
        struct stat st{};
        if (::fstatat(state_dir_fd, "registry-v1", &st, AT_SYMLINK_NOFOLLOW) != 0)
            return absent && errno == ENOENT;
        if (absent || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size <= 0) return false;
        const Files::StateGeneration current{
            static_cast<std::uint64_t>(st.st_ino),
            static_cast<std::uint64_t>(st.st_size),
            st.st_mtimespec.tv_sec,
            st.st_mtimespec.tv_nsec
        };
        return current == generation;
    }

    bool access(bool read_only, auto&& operation) {
        bool committed = false;
        try {
            files.update_state("registry-v1",state_limit,generation,[&](Bytes& bytes,bool unchanged) {
                // The bytes are empty if there is no file. Until there is
                // one, the defaults stay as they were made.
                if (!unchanged && !(bytes.empty() && parsed && absent)) {
                    parsed.emplace(bytes);
                    absent = bytes.empty();
                    outdated = absent || Reader{bytes}.scalar<Dword>() != format;
                }
                const auto before = parsed->next_id;
                if (!operation(*parsed)) {
                    // A redirected query can materialize WOW6432Node in
                    // its temporary view without committing that change.
                    if (parsed->next_id != before) {
                        parsed.reset();
                        generation = {};
                    }
                    return false;
                }
                parsed->publish(bytes);
                // Match Store's per-machine overlay on a subsequent reload.
                parsed->enter_zone();
                absent = outdated = false;
                committed = true;
                return true;
            });
            if (parsed && state_dir_fd < 0) {
                try { state_dir_fd = files.state_directory(); }
                catch (const FileError&) {}
            }
        } catch (...) {
            if (!read_only || !parsed) {
                generation = {};
                parsed.reset();
            }
            throw;
        }
        return committed;
    }
    // Some defaults are random, and all processes of the prefix must see the
    // same ones. Write them before a program can read the first. Most
    // programs never do, and leave the prefix without a registry file.
    void keep_defaults() {
        if (!std::exchange(unused,false)) return;
        try { access(false,[&](const Store&) { return outdated; }); }
        catch (const FileError&) {} // the operation that follows reports it
    }
    static bool reads_only(std::string_view op, const Call& call) {
        constexpr std::string_view names[]{"RegOpenKey","RegQueryValueEx","RegEnumKey","RegEnumKeyEx",
                                           "RegEnumValue","RegQueryInfoKey","RegFlushKey","RegQueryValue"};
        // Opening the 32-bit view may create its key.
        return std::ranges::find(names,op) != std::end(names) ||
               (op == "RegOpenKeyEx" && !(call.arg(3) & wow64_32)) || (op == "RegGetValue" && !(call.arg(3) & 0x20000));
    }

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
            const auto ref = store.find_key(key.path);
            if (!ref.key || ref.key->id != key.id) return true;
            const auto& now = subtree ? ref.key->tree : ref.key->local;
            return ((filter & change_name) && baseline.names!=now.names) ||
                   ((filter & last_set) && baseline.values!=now.values);
        }
    };

    using Watches = std::list<std::shared_ptr<Watch>>;
    Watches pending;
    std::atomic<std::size_t> pending_count{0};
    struct WatchOptions { Dword filter; bool subtree; };
    std::map<Va,WatchOptions> options;
    std::atomic<std::size_t> options_count{0};
    Events events;
    bool stopping{};
    std::condition_variable changed;
    std::shared_ptr<Files::StateWatch> watcher;
    std::thread monitor;
    std::size_t snapshots{};

    ~Impl() {
        stop();
        if (monitor.joinable()) monitor.join();
        if (state_dir_fd >= 0) ::close(state_dir_fd);
    }

    // Finish one-shot registrations under watch_mutex but deliver
    // events outside it, without nesting registry and wait-object locks.
    void finish(Watches& ready, auto&& matches, unsigned error=0) {
        std::size_t removed = 0;
        for (auto it=pending.begin(); it!=pending.end();) {
            auto& w = **it;
            if (!matches(w)) { ++it; continue; }
            w.done = true;
            w.error = error;
            ready.splice(ready.end(),pending,it++);
            ++removed;
        }
        if (removed) pending_count.fetch_sub(removed, std::memory_order_release);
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
            std::lock_guard lock(watch_mutex);
            if (stopping) return;
            stopping = true;
            finish(ready,[](const Watch&) { return true; },995);
            changed.notify_all();
        }
        deliver(ready);
    }

    void observe() {
        std::unique_lock lock(watch_mutex);
        while (!stopping) {
            if (pending.empty()) {
                watcher.reset();
                changed.wait(lock,[&] { return stopping || !pending.empty(); });
                continue;
            }
            auto active_watcher = watcher;
            Watches ready;
            unsigned error{};
            lock.unlock();
            try {
                const bool activity = active_watcher->wait();
                if (!activity) { lock.lock(); continue; }
                StripedRWLock::WriteGuard store_lock(store_rwlock);
                access(true,[&](const Store& store) {
                    std::lock_guard watch_lock(watch_mutex);
                    if (!stopping && !pending.empty()) {
                        ++snapshots;
                        finish(ready,[&](const Watch& w) { return w.changed(store); });
                    }
                    return false;
                });
            } catch (const FileError& failure) { error = failure.code; }
              catch (const std::bad_alloc&) { error = 8; }
            lock.lock();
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
        if (!filter || (filter & ~(thread_agnostic|15u)))
            throw FileError(87,"invalid registry notification filter");
        auto w = std::make_shared<Watch>();
        w->token = token;
        w->teb = teb;
        w->filter = filter;
        w->subtree = subtree;
        bool need_watcher = false;
        {
            std::lock_guard lock(watch_mutex);
            if (stopping) throw FileError(995,"registry stopping");
            if (pending.size()>=4096) throw FileError(8,"registry notification limit");
            // Windows keeps the first parameters until the key is closed.
            // A later call can rearm a one-shot event but cannot retarget it.
            if (const auto it=options.find(token); it!=options.end()) {
                w->filter = it->second.filter;
                w->subtree = it->second.subtree;
            }
            need_watcher = !watcher;
        }
        // Arm before taking the snapshot. A concurrent prefix writer either
        // contributes to the baseline or wakes the monitor after the commit.
        std::shared_ptr<Files::StateWatch> first;
        if (need_watcher) first = std::make_shared<Files::StateWatch>(files);
        {
            StripedRWLock::WriteGuard store_lock(store_rwlock);
            keep_defaults();
            access(true,[&](const Store& store) {
                const auto resolved = resolve(store, token);
                resolved.require(key_notify);
                w->key = resolved.to_open();
                w->baseline = w->subtree ? resolved.key->tree : resolved.key->local;
                return false;
            });
        }
        std::unique_lock lock(watch_mutex);
        if (stopping) throw FileError(995,"registry stopping");
        if (pending.size()>=4096) throw FileError(8,"registry notification limit");
        if (async) {
            if (events) w->signal = events(call.arg(3));
            if (!w->signal) throw FileError(6,"invalid registry event");
        }
        if (!monitor.joinable()) {
            try { monitor = std::thread([this] { observe(); }); }
            catch (const std::system_error&) { throw FileError(8,"registry watcher thread"); }
        }
        Watches registration{w};
        if (options.try_emplace(token,WatchOptions{filter,subtree}).second)
            options_count.fetch_add(1, std::memory_order_release);
        pending.splice(pending.end(),registration);
        pending_count.fetch_add(1, std::memory_order_release);
        if (first && !watcher) watcher = std::move(first);
        changed.notify_all();
        if (!async) {
            changed.wait(lock,[&] { return w->done; });
            if (w->error) throw FileError(w->error,"registry wait interrupted");
        }
    }

    // RegGetValue validates types and terminates strings even when a writer
    // stored an unterminated value. RegQueryValueEx still returns raw bytes.
    Dword get_value(const ResolvedKey& key, std::u16string_view name, bool known_ascii,
                    Dword flags, bool wide, Call& call) const {
        key.require(query_value);
        const auto& values = key.key->values;
        auto found = find_value(*key.key, name, known_ascii);
        if (found == values.end()) return 2;
        auto type = found->second.type;
        std::span<const std::byte> data = found->second.data;
        std::array<char16_t, 256> wide_stack;
        std::array<std::byte, 512> narrow_stack;
        std::u16string text;
        std::string narrow;
        if (string_type(type)) {
            if (data.size() % 2) throw FileError(13, "odd UTF-16 registry byte length");
            const bool do_expand = type == 2 && !(flags & 0x10000000);
            const auto units = data.size() / 2;
            const auto unit_at = [&](std::size_t idx) noexcept -> char16_t {
                char16_t u;
                std::memcpy(&u, data.data() + idx * 2, 2);
                return u;
            };
            const bool has_nul = units >= 1 && unit_at(units - 1) == 0;
            const bool has_double_nul = type != 7 || (units >= 2 && has_nul && unit_at(units - 2) == 0);
            if (!do_expand && wide && has_nul && has_double_nul) {
                // Already NUL-terminated UTF-16: zero-copy fast path.
            } else if (!do_expand && !wide && is_ascii_utf16_bytes(data)) {
                const std::size_t extra = (!has_nul ? 1u : 0u) +
                                          (type == 7 && (!has_double_nul) ? 1u : 0u);
                const auto total = units + extra;
                if (total <= narrow_stack.size()) {
                    for (std::size_t i = 0; i < units; ++i) narrow_stack[i] = data[i * 2];
                    for (std::size_t i = 0; i < extra; ++i) narrow_stack[units + i] = std::byte{};
                    data = {narrow_stack.data(), total};
                } else {
                    narrow.resize(total, '\0');
                    for (std::size_t i = 0; i < units; ++i) narrow[i] = static_cast<char>(data[i * 2]);
                    data = std::as_bytes(std::span(narrow));
                }
            } else if (!do_expand && wide && units + 2 <= wide_stack.size()) {
                if (!data.empty()) std::memcpy(wide_stack.data(), data.data(), data.size());
                std::size_t total = units;
                if (!total || wide_stack[total - 1]) wide_stack[total++] = 0;
                if (type == 7 && (total < 2 || wide_stack[total - 2])) wide_stack[total++] = 0;
                data = std::as_bytes(std::span(wide_stack.data(), total));
            } else {
                text.resize(units);
                if (!data.empty()) std::memcpy(text.data(), data.data(), data.size());
                if (do_expand) {
                    if (!expand) throw FileError(50, "environment unavailable");
                    text = expand(std::u16string_view(text).substr(0, text.find(u'\0')));
                    type = 1;
                }
                if (text.empty() || text.back()) text += u'\0';
                if (type == 7 && (text.size() < 2 || text[text.size() - 2])) text += u'\0';
                if (wide) data = std::as_bytes(std::span(text));
                else {
                    narrow = utf8(text);
                    data = std::as_bytes(std::span(narrow));
                }
            }
        }
        // For a REG_EXPAND_SZ the size is that of the longer of its two
        // forms, and the ANSI function asks for one byte more in advance.
        auto needed = Dword(data.size());
        if (found->second.type == 2) {
            NarrowValue raw_narrow;
            needed = std::max(needed, Dword(raw_narrow.view(found->second, wide).size()));
            if (!wide && !call.arg(5)) ++needed;
        }
        auto& m = call.memory;
        const auto output = call.arg(5), size = call.arg(6);
        const auto capacity = output ? m.read<Dword>(size) : 0;
        if (call.arg(4)) m.write(call.arg(4),type);
        if (size) m.write(size,needed);
        // A value of the wrong type is still copied when it fits.
        const bool fits = capacity >= data.size();
        if (output && fits && !data.empty()) m.write(output,data.data(),data.size());
        const auto types = flags & 0xffff;
        constexpr Dword masks[]{1,2,4,8,16,0,0,32,0,0,0,64};
        if (types && types != 0xffff && (type >= std::size(masks) || !(masks[type] & types)))
            return 1630;
        if (type == 3 && ((types == 0x18 && data.size() != 4) || (types == 0x48 && data.size() != 8)))
            return 1629;
        if (output && !fits) return 234;
        return 0;
    }

    ResolvedKey resolve(const Store& store, Va handle) const {
        if (const auto root_idx = predefined_index(handle); root_idx < std::size(roots)) {
            const auto& ref = store.root_refs[root_idx];
            return {*ref.path, ref.key->id, all_access, ref.key};
        }
        if (handle < first_handle || handle >= handle_limit) throw FileError(6, "invalid registry handle");
        OpenHandle opened{};
        {
            const auto& shard = handle_shards[handle_shard_of(handle)];
            StripedRWLockN<8>::ReadGuard lock(shard.rwlock);
            const auto it = shard.map.find(handle);
            if (it == shard.map.end()) throw FileError(6, "invalid registry handle");
            opened = it->second;
        }
        const auto ref = store.find_id(opened.id);
        if (!ref.key) throw FileError(1018, "key deleted");
        return {*ref.path, opened.id, opened.rights, ref.key};
    }

    Va publish_handle(OpenHandle opened) {
        const auto preferred = own_handle_shard();
        for (std::size_t step = 0; step < handle_shard_count; ++step) {
            const auto s = (preferred + step) & (handle_shard_count - 1);
            auto& shard = handle_shards[s];
            StripedRWLockN<8>::WriteGuard lock(shard.rwlock);
            if (shard.map.size() >= shard_capacity) continue;
            for (;;) {
                const auto slot = shard.next_slot++;
                if (shard.next_slot == shard_capacity) shard.next_slot = 0;
                const Va value = first_handle + slot * handle_shard_count + static_cast<Va>(s);
                if (shard.map.try_emplace(value, opened).second) return value;
            }
        }
        throw FileError(4, "registry handle table full");
    }

    // Parallel shared-read fast path: serves read-only queries under a
    // StripedRWLock ReadGuard when fstatat confirms registry-v1 is unchanged.
    // Returns std::nullopt when reload, WOW6432 redirection, or alias walk
    // requires the exclusive path.
    std::optional<Dword> try_invoke_readonly(std::string_view op, bool wide, Call& call) {
        StripedRWLock::ReadGuard store_lock(store_rwlock);
        if (!store_is_fresh()) return std::nullopt;
        const Store& store = *parsed;
        auto& m = call.memory;
        auto h = call.arg(0);
        auto arg = [&](unsigned i) { return call.arg(i); };
        auto dword = [&](unsigned i) { return static_cast<Dword>(call.arg(i)); };

        if (op == "RegOpenKey" && !h && !arg(1) && arg(2)) {
            m.write(arg(2), Va{});
            return 0;
        }
        const auto output = op == "RegOpenKey" ? arg(2) : op == "RegOpenKeyEx" ? arg(4) : 1;
        if (!output) throw FileError(87, "missing registry key result");
        ResolvedKey base;
        try { base = resolve(store, h); }
        catch (const FileError&) {
            if (op == "RegOpenKeyEx" && wide && arg(4)) m.write(arg(4), Va{});
            throw;
        }
        if (op == "RegFlushKey") return 0;
        if (op == "RegQueryInfoKey") { query_info(store, base, wide, call); return 0; }
        if (op == "RegEnumKey" || op == "RegEnumKeyEx") { enum_key(store, base, wide, op.ends_with("Ex"), call); return 0; }
        if (op == "RegEnumValue") { enum_value(store, base, wide, call); return 0; }

        StackText subkey;
        subkey.read(call, 1, wide);
        if (op == "RegQueryValueEx") {
            if (subkey.size > 16383) throw FileError(87, "registry value name too long");
            base.require(query_value);
            if (arg(2) || (arg(4) && !arg(5))) throw FileError(87, "invalid query parameters");
            const auto found = find_value(*base.key, subkey.view(), subkey.ascii);
            if (found == base.key->values.end()) {
                if (arg(5) && !arg(4)) m.write<Dword>(arg(5), 0);
                return 2;
            }
            return copy_value(found->second, wide, m, arg(3), arg(4), arg(5));
        }
        if (op == "RegGetValue") {
            const auto flags = dword(3);
            if ((flags & ~0x3003ffffu) || (flags & 0x30000) == 0x30000 || (arg(5) && !arg(6)))
                throw FileError(87, "invalid RegGetValue parameters");
            StackText name;
            name.read(call, 2, wide);
            if (name.size > 16383) throw FileError(87, "registry value name too long");
            if (!subkey.empty()) {
                const auto sub_rights = query_value | ((flags & 0x30000) >> 8);
                const auto fast = store.fast_open_readonly(base, subkey.view(), subkey.ascii, sub_rights);
                if (fast.kind == Store::FastOpenKind::NotFound) return 2;
                if (fast.kind != Store::FastOpenKind::Found) return std::nullopt;
                base = fast.key;
            }
            return get_value(base, name.view(), name.ascii, flags, wide, call);
        }
        if (op == "RegQueryValue") {
            base.require(query_value);
            if (!subkey.empty()) {
                const auto fast = store.fast_open_readonly(base, subkey.view(), subkey.ascii, base.rights);
                if (fast.kind == Store::FastOpenKind::NotFound) return 2;
                if (fast.kind != Store::FastOpenKind::Found) return std::nullopt;
                base = fast.key;
            }
            if (arg(2) && !arg(3)) throw FileError(87, "missing default value capacity");
            const auto it = base.key->values.find(std::u16string_view{});
            if (it == base.key->values.end()) return 2;
            return copy_value(it->second, wide, m, 0, arg(2), arg(3));
        }
        // RegOpenKey / RegOpenKeyEx (non-WOW6432)
        const bool ex = op.ends_with("Ex");
        const auto options = ex ? dword(2) : 0;
        if (options & ~option_backup)
            throw FileError(options & ~0x1fu ? 87 : 50, "unsupported registry key options");
        auto rights = ex ? dword(3) : all_access;
        if ((rights & 0x300) == 0x300) throw FileError(87, "conflicting registry views");
        if (rights & 0x10000000) rights |= all_access;
        if (rights & 0x80000000u) rights |= 0x20019;
        if (rights & 0x40000000u) rights |= 0x20006;
        if ((options & option_backup) || (rights & 0x2000000)) rights |= all_access;
        const auto target = arg(ex ? 4 : 2);
        if (!target) throw FileError(87, "missing registry key result");
        writable(m, target, sizeof(Va));
        if (subkey.empty() && (!ex || predefined_index(h) < std::size(roots))) {
            m.write(target, h);
            return 0;
        }
        try {
            const auto fast = store.fast_open_readonly(base, subkey.view(), subkey.ascii, rights);
            if (fast.kind == Store::FastOpenKind::NotFound) {
                m.write(target, Va{});
                return 2;
            }
            if (fast.kind != Store::FastOpenKind::Found) return std::nullopt;
            const Va token = publish_handle(OpenHandle{fast.key.id, rights});
            m.write(target, token);
            return 0;
        } catch (const FileError&) {
            m.write(target, Va{});
            throw;
        }
    }

    Dword invoke(std::string_view op, bool wide, Call& call, Va teb) {
        if (op=="RegNotifyChangeKeyValue") { notify(call,teb); return 0; }
        auto h = call.arg(0);
        if (op == "RegCloseKey") {
            if (predefined_index(h) >= std::size(roots)) {
                if (h < first_handle || h >= handle_limit) throw FileError(6, "invalid registry handle");
                auto& shard = handle_shards[handle_shard_of(h)];
                StripedRWLockN<8>::WriteGuard hlock(shard.rwlock);
                if (!shard.map.erase(h)) throw FileError(6, "invalid registry handle");
            }
            if (!pending_count.load(std::memory_order_acquire) &&
                !options_count.load(std::memory_order_acquire)) return 0;
            Watches ready;
            {
                std::lock_guard wlock(watch_mutex);
                if (options.erase(h)) options_count.fetch_sub(1, std::memory_order_release);
                finish(ready,[&](const Watch& w) { return w.token==h; });
            }
            deliver(ready);
            return 0;
        }
        if (reads_only(op, call)) {
            if (const auto fast = try_invoke_readonly(op, wide, call)) return *fast;
        }
        Watches ready;
        StripedRWLock::WriteGuard store_lock(store_rwlock);
        keep_defaults();
        auto& m = call.memory;
        auto arg = [&](unsigned i) { return call.arg(i); };
        auto dword = [&](unsigned i) { return static_cast<Dword>(call.arg(i)); };

        // Defer handle publication until durable storage succeeds.
        std::optional<OpenHandle> opened;
        Va token{}, result{}, disposition{};
        Dword action{}, status{};
        const bool committed = access(reads_only(op,call),[&](Store& store) {
            // RegOpenKey(NULL, NULL) succeeds with a null key.
            if (op == "RegOpenKey" && !h && !arg(1) && arg(2)) { result = arg(2); return false; }
            if (op == "RegRenameKey" && !arg(1) && !arg(2)) throw FileError(87, "missing registry key name");
            const auto output = op == "RegOpenKey" ? arg(2) : op == "RegOpenKeyEx" ? arg(4) : 1;
            if (!output) throw FileError(87, "missing registry key result");
            ResolvedKey base;
            try { base = resolve(store, h); }
            catch (const FileError&) {
                if (op == "RegOpenKeyEx" && wide && arg(4)) m.write(arg(4),Va{});
                throw;
            }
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
            StackText subkey;
            subkey.read(call, 1, wide);
            if (op == "RegGetValue") {
                const auto flags = dword(3);
                if ((flags & ~0x3003ffffu) || (flags & 0x30000) == 0x30000 || (arg(5) && !arg(6)))
                    throw FileError(87, "invalid RegGetValue parameters");
                StackText name;
                name.read(call, 2, wide);
                if (name.size > 16383) throw FileError(87, "registry value name too long");
                if (!subkey.empty()) {
                    const auto sub_rights = query_value | ((flags & 0x30000) >> 8);
                    const auto fast = store.fast_open_readonly(base, subkey.view(), subkey.ascii, sub_rights);
                    if (fast.kind == Store::FastOpenKind::NotFound) { status = 2; return false; }
                    if (fast.kind == Store::FastOpenKind::Found) {
                        base = fast.key;
                    } else {
                        const auto opened_sub = store.open(base.to_open(), subkey.view(), sub_rights, false).key;
                        const auto ref = store.find_key(opened_sub.path);
                        base = {*ref.path, opened_sub.id, opened_sub.rights, ref.key};
                    }
                }
                status = get_value(base, name.view(), name.ascii, flags, wide, call);
                return false;
            }
            if (op == "RegSetValue" || op == "RegQueryValue") {
                // Legacy calls name a subkey, not a value. RegSetValue only
                // accepts a NUL-terminated REG_SZ and deliberately ignores cbData.
                const bool set = op == "RegSetValue";
                base.require(set ? set_value : query_value);
                if (set && (dword(2) != 1 || !arg(3))) throw FileError(87,"invalid default value");
                if (!subkey.empty()) {
                    if (!set) {
                        const auto fast = store.fast_open_readonly(base, subkey.view(), subkey.ascii, base.rights);
                        if (fast.kind == Store::FastOpenKind::NotFound) { status = 2; return false; }
                        if (fast.kind == Store::FastOpenKind::Found) {
                            base = fast.key;
                        } else {
                            const auto opened_sub = store.open(base.to_open(), subkey.view(), base.rights, false).key;
                            const auto ref = store.find_key(opened_sub.path);
                            base = {*ref.path, opened_sub.id, opened_sub.rights, ref.key};
                        }
                    } else {
                        const auto opened_sub = store.open(base.to_open(), subkey.view(), base.rights, true).key;
                        const auto ref = store.find_key(opened_sub.path);
                        base = {*ref.path, opened_sub.id, opened_sub.rights, ref.key};
                    }
                }
                auto& key = *base.key;
                if (!set) {
                    if (arg(2) && !arg(3)) throw FileError(87,"missing default value capacity");
                    const auto it = key.values.find(std::u16string_view{});
                    if (it == key.values.end()) { status = 2; return false; }
                    status = copy_value(it->second,wide,m,0,arg(2),arg(3));
                    return false;
                }
                StackText value;
                value.read(call, 3, wide);
                const auto v = value.view();
                Bytes raw((v.size() + 1) * sizeof(char16_t), std::byte{});
                if (!v.empty()) std::memcpy(raw.data(), v.data(), v.size() * sizeof(char16_t));
                key.values[u""] = Value{1, std::move(raw), {}};
                store.change(base.path, last_set);
            } else if (op.starts_with("RegOpenKey") || op.starts_with("RegCreateKey")) {
                const bool create = op.starts_with("RegCreateKey");
                const bool ex = op.ends_with("Ex");
                const auto options = ex ? dword(create ? 4 : 2) : 0;
                if (create && ex && dword(2)) throw FileError(87, "invalid registry options");
                // Symbolic links between keys are not supported.
                if (options & ~(create ? option_volatile | option_backup : option_backup))
                    throw FileError(options & ~0x1fu ? 87 : 50, "unsupported registry key options");
                auto rights = ex ? dword(create ? 5 : 3) : all_access;
                if ((rights & 0x300) == 0x300) throw FileError(87, "conflicting registry views");
                if (rights & 0x10000000) rights |= all_access;
                if (rights & 0x80000000u) rights |= 0x20019;
                if (rights & 0x40000000u) rights |= 0x20006;
                if ((options & option_backup) || (rights & 0x2000000)) rights |= all_access;
                const auto target = arg(ex ? (create ? 7 : 4) : 2);
                disposition = create && ex ? arg(8) : 0;
                if (!target) throw FileError(create && ex ? 1010 : 87, "missing registry key result");
                writable(m, target, sizeof(Va));
                if (disposition) writable(m, disposition, sizeof(Dword));
                // The legacy functions and the predefined keys return the
                // same handle for an empty path. A failed open clears it.
                if (!create && subkey.empty() && (!ex || predefined_index(h) < std::size(roots))) {
                    result = target;
                    token = h;
                    return false;
                }
                if (!create) {
                    try {
                        const auto fast = store.fast_open_readonly(base, subkey.view(), subkey.ascii, rights);
                        if (fast.kind == Store::FastOpenKind::NotFound) {
                            m.write(target, Va{});
                            status = 2;
                            return false;
                        }
                        if (fast.kind == Store::FastOpenKind::Found) {
                            result = target;
                            action = 2;
                            opened = OpenHandle{fast.key.id, rights};
                            return false;
                        }
                    } catch (const FileError&) {
                        m.write(target, Va{});
                        throw;
                    }
                }
                Store::Opened key;
                try {
                    StackText cat;
                    if (create && ex) cat.read(call, 3, wide);
                    key = store.open(base.to_open(), subkey.view(), rights, create, cat.view(),
                                     options & option_volatile);
                } catch (const FileError&) {
                    if (!create) m.write(target,Va{});
                    throw;
                }
                result = target;
                action = key.created ? 1 : 2;
                opened = OpenHandle{key.key.id, key.key.rights};
                if (!key.changed) return false;
            } else if (op == "RegDeleteTree" || op == "RegDeleteKey" || op == "RegDeleteKeyEx") {
                if (op == "RegDeleteKeyEx" && (dword(3) || (dword(2) & ~0x300u)))
                    throw FileError(87, "invalid deletion options");
                if (op == "RegDeleteTree") base.require(set_value);
                if (op != "RegDeleteTree" && !arg(1)) throw FileError(87, "missing subkey");
                auto del_base = base.to_open();
                if (op == "RegDeleteKeyEx" && dword(2)) del_base.rights = (del_base.rights & ~0x300u) | dword(2);
                store.remove(del_base, subkey.view(), op == "RegDeleteTree");
            } else if (op == "RegRenameKey") {
                base.require(create_sub_key);
                auto key = subkey.empty() ? base.to_open() : store.open(base.to_open(), subkey.view(), base.rights, false).key;
                StackText new_name;
                new_name.read(call, 2, wide);
                store.rename(key.path, new_name.view());
            } else if (op == "RegCopyTree") {
                const auto target = resolve(store, arg(2));
                target.require(set_value | create_sub_key);
                store.copy(store.open(base.to_open(), subkey.view(), base.rights, false).key.path,
                           std::u16string(target.path));
            } else {
                // The KeyValue functions name a subkey before the value.
                unsigned first = 2;
                if (op == "RegSetKeyValue" || op == "RegDeleteKeyValue") {
                    const bool set = op == "RegSetKeyValue";
                    if (!subkey.empty()) {
                        const auto opened_sub = store.open(base.to_open(), subkey.view(), set_value, set).key;
                        const auto ref = store.find_key(opened_sub.path);
                        base = {*ref.path, opened_sub.id, opened_sub.rights, ref.key};
                    }
                    subkey.read(call, 2, wide);
                    first = set ? 3 : 0;
                }
                if (subkey.size > 16383) throw FileError(87, "registry value name too long");
                if (op == "RegQueryValueEx") {
                    base.require(query_value);
                    if (arg(2) || (arg(4) && !arg(5))) throw FileError(87, "invalid query parameters");
                    auto found = find_value(*base.key, subkey.view(), subkey.ascii);
                    if (found == base.key->values.end()) {
                        if (arg(5) && !arg(4)) m.write<Dword>(arg(5), 0);
                        status = 2;
                        return false;
                    }
                    status = copy_value(found->second, wide, m, arg(3), arg(4), arg(5));
                    return false;
                }
                auto& values = base.key->values;
                if (op == "RegDeleteValue" || op == "RegDeleteKeyValue") {
                    base.require(set_value);
                    const auto it = find_value_mut(*base.key, subkey.view(), subkey.ascii);
                    if (it == values.end()) throw FileError(2, "value missing");
                    values.erase(it);
                } else {
                    base.require(set_value);
                    if (first == 2) {
                        if (dword(2)) throw FileError(87, "reserved parameter");
                        first = 3;
                    }
                    const auto type = dword(first), size = dword(first+2);
                    const auto source = arg(first+1);
                    if (size > state_limit) throw FileError(8, "registry value too large");
                    Bytes data(size);
                    if (size) m.read(source, data.data(), size);
                    // A string passed without its NUL is stored with it when
                    // the NUL is what follows in memory.
                    if (const std::size_t unit = wide ? 2 : 1; string_type(type) && size >= unit && size % unit == 0) {
                        std::byte next[2]{};
                        const auto last = std::span(data).last(unit);
                        if (std::ranges::any_of(last,[](std::byte b) { return b != std::byte{}; })) {
                            try {
                                m.read(source+size,next,unit);
                                if (next[0] == std::byte{} && next[1] == std::byte{}) data.resize(size+unit);
                            } catch (const MemoryFault&) {}
                        }
                    }
                    if (!wide && string_type(type)) data = to_wide(data);
                    auto name = subkey.ascii ? folded_name(subkey.to_string()) : fold_case(subkey.view());
                    auto [it, inserted] = values.try_emplace(std::move(name));
                    if (inserted) it->second.name = subkey.to_string();
                    it->second.type = type;
                    it->second.data = std::move(data);
                }
                store.change(base.path, last_set);
            }
            return true;
        });
        if (result) {
            if (opened) token = publish_handle(*opened);
            m.write(result, token);
            if (disposition) m.write(disposition, action);
        }
        if (committed && pending_count.load(std::memory_order_acquire)) {
            std::lock_guard wlock(watch_mutex);
            finish(ready,[&](const Watch& w) { return w.changed(*parsed); });
        }
        if (!ready.empty()) deliver(ready);
        return status;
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
        auto key = store.open(machine,session_path,all_access,true).key;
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

void Registry::prepare() { impl_->unused = true; }
Registry::~Registry() = default;

std::optional<std::u16string> Registry::class_string(
    std::u16string_view key, std::u16string_view value, bool user) const {
    const auto path = fold_case(key), name = fold_case(value);
    std::optional<std::u16string> result;
    bool expand = false;
    auto query_store = [&](const Store& store) {
        constexpr std::u16string_view sources[]{
            u"hkcu\\software\\classes\\", u"hkcr\\", u"hklm\\software\\classes\\"
        };
        std::array<char16_t, 512> stack;
        std::u16string heap;
        for (unsigned i = user ? 0 : 1; i < std::size(sources); ++i) {
            std::u16string_view full;
            const auto src = sources[i];
            if (src.size() + path.size() <= stack.size()) {
                std::memcpy(stack.data(), src.data(), src.size() * 2);
                std::memcpy(stack.data() + src.size(), path.data(), path.size() * 2);
                full = {stack.data(), src.size() + path.size()};
            } else {
                heap.assign(src);
                heap.append(path);
                full = heap;
            }
            const auto ref = store.find_key(full);
            if (!ref.key) continue;
            const auto it = ref.key->values.find(name);
            if (it == ref.key->values.end()) continue;
            const auto& [type,data,display] = it->second;
            if ((type!=1 && type!=2) || data.empty() || (data.size() & 1) || data.size()>65536)
                break;
            std::u16string text(data.size()/2,0);
            std::memcpy(text.data(),data.data(),data.size());
            result = text.substr(0,text.find(u'\0'));
            expand = type == 2;
            break;
        }
    };
    bool done = false;
    {
        StripedRWLock::ReadGuard lock(impl_->store_rwlock);
        if (impl_->store_is_fresh()) {
            query_store(*impl_->parsed);
            done = true;
        }
    }
    if (!done) {
        StripedRWLock::WriteGuard lock(impl_->store_rwlock);
        impl_->access(true,[&](const Store& store) {
            query_store(store);
            return false;
        });
    }
    if (expand && impl_->expand) return impl_->expand(*result);
    return result;
}

std::map<std::u16string,std::u16string> Registry::strings(std::u16string_view key) const {
    std::map<std::u16string,std::u16string> result;
    auto query_store = [&](const Store& store) {
        const auto ref = store.find_key(key);
        if (!ref.key) return;
        for (const auto& [name,value] : ref.key->values) {
            const auto& [type,data,display] = value;
            if ((type != 1 && type != 2) || // REG_SZ, REG_EXPAND_SZ
                (data.size() & 1) || data.size() > 65536) continue;
            std::u16string text(data.size()/2,0);
            std::memcpy(text.data(),data.data(),data.size());
            result[name] = text.substr(0,text.find(u'\0'));
        }
    };
    {
        StripedRWLock::ReadGuard lock(impl_->store_rwlock);
        if (impl_->store_is_fresh()) {
            query_store(*impl_->parsed);
            return result;
        }
    }
    StripedRWLock::WriteGuard lock(impl_->store_rwlock);
    impl_->access(true,[&](const Store& store) {
        query_store(store);
        return false;
    });
    return result;
}

std::u16string Registry::key_path(Va handle) const {
    std::u16string result;
    auto query_store = [&](const Store& store) {
        const auto key = impl_->resolve(store, handle);
        // Keys are found by folded paths but keep the spelling of their names.
        const auto root = key.path.substr(0, key.path.find(u'\\'));
        result = root == u"hklm" ? u"\\REGISTRY\\MACHINE" : root == u"hku" ? u"\\REGISTRY\\USER" :
                 root == u"hkcr" ? u"\\REGISTRY\\MACHINE\\SOFTWARE\\Classes" :
                 root == u"hkcc" ? u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Hardware Profiles\\Current" :
                 u"\\REGISTRY\\USER\\" + sids::user_text();
        for (auto at = root.size(); at < key.path.size();) {
            at = std::min(key.path.find(u'\\', at + 1), key.path.size());
            result += u'\\' + store.find_key(key.path.substr(0, at)).key->name;
        }
    };
    {
        StripedRWLock::ReadGuard lock(impl_->store_rwlock);
        if (impl_->store_is_fresh()) {
            query_store(*impl_->parsed);
            return result;
        }
    }
    StripedRWLock::WriteGuard lock(impl_->store_rwlock);
    impl_->keep_defaults();
    impl_->access(true,[&](const Store& store) {
        query_store(store);
        return false;
    });
    return result;
}

bool Registry::owns_handle(Va token) { return token>=first_handle && token<handle_limit; }
bool Registry::supports(std::string_view name) {
    return !operation(name).empty() || name == "RegOpenCurrentUser";
}

void Registry::bind_events(Events events) {
    std::lock_guard lock(impl_->watch_mutex);
    impl_->events = std::move(events);
}

void Registry::thread_exit(Va teb) {
    if (!impl_->pending_count.load(std::memory_order_acquire)) return;
    Impl::Watches ready;
    {
        std::lock_guard lock(impl_->watch_mutex);
        impl_->finish(ready,[&](const Impl::Watch& w) {
            return w.teb==teb && !(w.filter & thread_agnostic);
        });
    }
    Impl::deliver(ready);
}

void Registry::request_stop() { impl_->stop(); }

Registry::WatchStats Registry::watch_stats() const {
    std::lock_guard lock(impl_->watch_mutex);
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
        status = impl_->invoke(op, !name.ends_with('A'), call, teb);
        if (!status) return 0;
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
