#include "win64/runtime/environment.hpp"

#include "win64/abi/call.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace transmute::win64 {
namespace {

using Text = std::u16string;
using View = std::u16string_view;
struct Variable { Text name, value; std::string narrow; };
using Variables = std::map<Text, Variable, std::less<>>;
constexpr std::size_t max_units = Environment::max_block_units;
constexpr std::size_t max_variable = 32767;

inline void cpu_relax() noexcept {
#if defined(__aarch64__)
    __builtin_arm_isb(15);
#elif defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#endif
}

// Reader-striped shared/exclusive lock: each reader increments only its own
// 128-byte cache-line-isolated stripe while `writer_active_` stays shared-clean
// across all cores, giving near-linear read scaling on 8-16 threads.
class StripedRWLock {
    static constexpr std::size_t stripe_count = 32;
    struct alignas(128) Stripe {
        std::atomic<std::uint32_t> readers{0};
    };
    std::array<Stripe, stripe_count> stripes_{};
    alignas(128) std::atomic<bool> writer_active_{false};
    std::atomic<bool> writer_waiting_{false};
    std::mutex writer_mutex_;
    std::mutex wait_mutex_;
    std::condition_variable reader_cv_;
    std::condition_variable drain_cv_;

    static std::size_t own_stripe() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t slot = next.fetch_add(1, std::memory_order_relaxed) & (stripe_count - 1);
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
    StripedRWLock() = default;
    StripedRWLock(const StripedRWLock&) = delete;
    StripedRWLock& operator=(const StripedRWLock&) = delete;

    std::size_t lock_shared() {
        const auto idx = own_stripe();
        auto& s = stripes_[idx];
        for (;;) {
            if (writer_active_.load(std::memory_order_acquire)) {
                wait_for_writer();
                continue;
            }
            s.readers.fetch_add(1, std::memory_order_seq_cst);
            if (!writer_active_.load(std::memory_order_seq_cst)) return idx;
            if (s.readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                writer_waiting_.load(std::memory_order_seq_cst)) {
                wake_writer();
            }
            wait_for_writer();
        }
    }

    void unlock_shared(std::size_t idx) {
        if (stripes_[idx].readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
            writer_waiting_.load(std::memory_order_seq_cst)) {
            wake_writer();
        }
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
        StripedRWLock& lock;
        std::size_t stripe;
        explicit ReadGuard(StripedRWLock& l) : lock(l), stripe(l.lock_shared()) {}
        ~ReadGuard() { lock.unlock_shared(stripe); }
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
    };

    struct WriteGuard {
        StripedRWLock& lock;
        explicit WriteGuard(StripedRWLock& l) : lock(l) { lock.lock(); }
        ~WriteGuard() { lock.unlock(); }
        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;
    };
};

enum class EnvOp : std::uint8_t {
    None,
    GetVarW, GetVarA, SetVarW, SetVarA,
    GetStrings, GetStringsA, GetStringsW,
    FreeStringsA, FreeStringsW,
    ExpandA, ExpandW,
};

EnvOp find_env_op(std::string_view name) noexcept {
    switch (name.size()) {
    case 21:
        if (name == "GetEnvironmentStrings") return EnvOp::GetStrings;
        return EnvOp::None;
    case 22:
        if (name == "GetEnvironmentStringsW") return EnvOp::GetStringsW;
        if (name == "GetEnvironmentStringsA") return EnvOp::GetStringsA;
        return EnvOp::None;
    case 23:
        if (name == "GetEnvironmentVariableW") return EnvOp::GetVarW;
        if (name == "GetEnvironmentVariableA") return EnvOp::GetVarA;
        if (name == "SetEnvironmentVariableW") return EnvOp::SetVarW;
        if (name == "SetEnvironmentVariableA") return EnvOp::SetVarA;
        if (name == "FreeEnvironmentStringsW") return EnvOp::FreeStringsW;
        if (name == "FreeEnvironmentStringsA") return EnvOp::FreeStringsA;
        return EnvOp::None;
    case 25:
        if (name == "ExpandEnvironmentStringsW") return EnvOp::ExpandW;
        if (name == "ExpandEnvironmentStringsA") return EnvOp::ExpandA;
        return EnvOp::None;
    default:
        return EnvOp::None;
    }
}

// Guest defaults describe only the prefix. SetEnvironmentVariable is process
// local. A new top-level process starts fresh unless given explicit overrides.
constexpr View defaults[] = {
    u"APPDATA=C:\\Users\\Transmute\\AppData\\Roaming",
    u"COMPUTERNAME=TRANSMUTE", u"LOCALAPPDATA=C:\\Users\\Transmute\\AppData\\Local",
    u"OS=Windows_NT", u"PATH=C:\\Windows\\System32;C:\\Windows", u"PATHEXT=.COM;.EXE;.BAT;.CMD",
    u"PROCESSOR_ARCHITECTURE=AMD64", u"ProgramData=C:\\ProgramData", u"ProgramFiles=C:\\Program Files",
    u"SystemDrive=C:", u"SystemRoot=C:\\Windows", u"TEMP=C:\\Temp", u"TMP=C:\\Temp",
    u"USERNAME=Transmute", u"USERPROFILE=C:\\Users\\Transmute", u"windir=C:\\Windows"
};

void validate(View name, bool drive = false) {
    if (name.empty() || (name.find(u'=') != name.npos && !drive))
        throw FileError(87, "invalid environment name");
    if (name.size() > max_variable)
        throw FileError(206, "environment variable too long");
    if (std::ranges::any_of(name, [](char16_t ch) { return ch >= 0xd800 && ch <= 0xdfff; }))
        (void)utf8(name);
}

// Keep the bytes already produced by validation for GetEnvironmentVariableA.
std::string validated_value(View value) {
    if (value.size() > max_variable) throw FileError(206, "environment variable too long");
    return utf8(value);
}

// O(1) open-addressed index pointing into the sorted std::map nodes (stable across swap).
struct FlatIndex {
    struct Slot {
        std::uint64_t hash{};
        const Text* key{};
        const Variable* var{};
    };
    std::vector<Slot> slots;
    std::size_t mask{};

    static std::uint64_t hash_view(View s) noexcept {
        std::uint64_t h = 0xcbf29ce484222325ULL;
        for (const char16_t ch : s) {
            h ^= static_cast<std::uint64_t>(ch);
            h *= 0x100000001b3ULL;
        }
        return h ? h : 1ULL;
    }

    void rebuild(const Variables& variables) {
        slots.clear();
        mask = 0;
        if (variables.empty()) return;
        std::size_t cap = 32;
        while (cap < variables.size() * 2) cap <<= 1;
        slots.assign(cap, Slot{});
        mask = cap - 1;
        for (const auto& [k, v] : variables) {
            const auto h = hash_view(k);
            std::size_t idx = static_cast<std::size_t>(h) & mask;
            while (slots[idx].hash) idx = (idx + 1) & mask;
            slots[idx] = {h, &k, &v};
        }
    }

    void swap(FlatIndex& other) noexcept {
        slots.swap(other.slots);
        std::swap(mask, other.mask);
    }

    const Variable* find_folded(View folded, std::uint64_t h) const noexcept {
        if (slots.empty()) return nullptr;
        std::size_t idx = static_cast<std::size_t>(h) & mask;
        for (;;) {
            const auto& s = slots[idx];
            if (!s.hash) return nullptr;
            if (s.hash == h && *s.key == folded) return s.var;
            idx = (idx + 1) & mask;
        }
    }

    const Variable* find(View name) const {
        if (slots.empty()) return nullptr;
        std::array<char16_t, 256> key;
        if (name.size() <= key.size()) {
            std::uint64_t h = 0xcbf29ce484222325ULL;
            bool ascii = true;
            for (std::size_t i = 0; i < name.size(); ++i) {
                auto ch = name[i];
                if (ch >= 128) { ascii = false; break; }
                if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
                key[i] = ch;
                h = (h ^ static_cast<std::uint64_t>(ch)) * 0x100000001b3ULL;
            }
            if (ascii) return find_folded(View(key.data(), name.size()), h ? h : 1ULL);
        }
        const auto folded = fold_case(name);
        return find_folded(folded, hash_view(folded));
    }
};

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

// Single-pass stack-buffered ASCII reader, validator, folder, and FNV-1a hasher
// for GetEnvironmentVariableW/A. Falls back for non-ASCII, empty, '=', or >255 chars.
struct FastName {
    std::array<char16_t, 256> folded;
    std::size_t size{};
    std::uint64_t hash{};
    bool ok{};

    FastName(Memory& memory, Va address, bool wide) {
        if (!address) return;
        const auto left = page_size - address % page_size;
        std::uint64_t h = 0xcbf29ce484222325ULL;
        if (wide) {
            const auto limit = std::min<std::size_t>(folded.size(), left / 2);
            if (!limit) return;
            std::size_t i = 0;
            while (i < limit) {
                const auto chunk = std::min<std::size_t>(i == 0 ? 64 : limit - i, limit - i);
                memory.read(address + i * 2, folded.data() + i, chunk * 2);
                const auto end = i + chunk;
                for (; i < end; ++i) {
                    auto ch = folded[i];
                    if (!ch) {
                        if (!i) return;
                        size = i;
                        hash = h ? h : 1ULL;
                        ok = true;
                        return;
                    }
                    if (ch >= 128 || ch == u'=') return;
                    if (ch >= u'A' && ch <= u'Z') {
                        ch = static_cast<char16_t>(ch + 32);
                        folded[i] = ch;
                    }
                    h = (h ^ static_cast<std::uint64_t>(ch)) * 0x100000001b3ULL;
                }
            }
            return;
        }
        std::array<unsigned char, 256> bytes;
        const auto limit = std::min<std::size_t>(bytes.size(), left);
        std::size_t i = 0;
        while (i < limit) {
            const auto chunk = std::min<std::size_t>(i == 0 ? 64 : limit - i, limit - i);
            memory.read(address + i, bytes.data() + i, chunk);
            const auto end = i + chunk;
            for (; i < end; ++i) {
                auto b = bytes[i];
                if (!b) {
                    if (!i) return;
                    size = i;
                    hash = h ? h : 1ULL;
                    ok = true;
                    return;
                }
                if (b >= 128 || b == '=') return;
                if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + 32);
                folded[i] = b;
                h = (h ^ static_cast<std::uint64_t>(b)) * 0x100000001b3ULL;
            }
        }
    }
    View view() const noexcept { return {folded.data(), size}; }
};

// Page-bounded chunked NUL-terminated reader for ExpandEnvironmentStringsW/A.
template<class T, std::size_t StackCap>
bool read_terminated(Memory& memory, Va address, std::size_t limit,
                     std::array<T, StackCap>& stack, std::basic_string<T>& heap, std::size_t& out_len) {
    std::size_t total = 0;
    bool spilled = false;
    while (total < limit) {
        const auto cur = address + total * sizeof(T);
        const auto page_left = (page_size - cur % page_size) / sizeof(T);
        const auto step = std::max<std::size_t>(1, page_left);
        if (!spilled) {
            const auto room = std::min<std::size_t>(StackCap - total, limit - total);
            const auto cap = total == 0 ? std::min<std::size_t>(room, 128) : room;
            const auto n = std::min(cap, step);
            memory.read(cur, stack.data() + total, n * sizeof(T));
            if (const auto* end = std::char_traits<T>::find(stack.data() + total, n, T{})) {
                out_len = total + static_cast<std::size_t>(end - (stack.data() + total));
                return true;
            }
            total += n;
            if (total == StackCap && total < limit) {
                heap.assign(stack.data(), StackCap);
                spilled = true;
            }
        } else {
            std::array<T, 256> chunk;
            const auto n = std::min<std::size_t>({chunk.size(), limit - total, step});
            memory.read(cur, chunk.data(), n * sizeof(T));
            if (const auto* end = std::char_traits<T>::find(chunk.data(), n, T{})) {
                heap.append(chunk.data(), static_cast<std::size_t>(end - chunk.data()));
                out_len = heap.size();
                return false;
            }
            heap.append(chunk.data(), n);
            total += n;
        }
    }
    throw std::runtime_error("unterminated guest string");
}

struct EnvInput {
    std::array<char16_t, 512> stack;
    Text heap;
    const char16_t* data{};
    std::size_t size{};
    bool ascii{};

    View view() const noexcept { return {data, size}; }

    EnvInput(Memory& memory, Va ptr, bool wide) {
        if (!ptr) throw FileError(87, "null environment argument");
        if (wide) {
            const bool on_stack = read_terminated(memory, ptr, 32768, stack, heap, size);
            data = on_stack ? stack.data() : heap.data();
            ascii = is_ascii_wide(data, size);
            return;
        }
        std::array<char, 512> raw_stack;
        std::string raw_heap;
        std::size_t raw_len = 0;
        const bool on_stack = read_terminated(memory, ptr, 32768, raw_stack, raw_heap, raw_len);
        const char* raw_ptr = on_stack ? raw_stack.data() : raw_heap.data();
        if (is_ascii_narrow(raw_ptr, raw_len)) {
            size = raw_len;
            ascii = true;
            if (size <= stack.size()) {
                for (std::size_t i = 0; i < size; ++i) stack[i] = static_cast<unsigned char>(raw_ptr[i]);
                data = stack.data();
            } else {
                heap.resize(size);
                for (std::size_t i = 0; i < size; ++i) heap[i] = static_cast<unsigned char>(raw_ptr[i]);
                data = heap.data();
            }
            return;
        }
        heap = utf16(std::string_view(raw_ptr, raw_len));
        data = heap.data();
        size = heap.size();
        ascii = false;
    }
};

void insert(Variables& variables, View entry) {
    // The Windows block can carry special current-drive entries, e.g.
    // =C:=C:\\work. The separator is the second equals sign for such keys.
    const auto at = entry.find(u'=', 1);
    if (at == entry.npos) throw FileError(87, "expected NAME=VALUE");
    const auto name = entry.substr(0, at), value = entry.substr(at + 1);
    const bool drive = name.size() == 3 && name.front() == u'=' && name.back() == u':' &&
        ((name[1] >= u'A' && name[1] <= u'Z') || (name[1] >= u'a' && name[1] <= u'z'));
    validate(name, drive);
    variables.insert_or_assign(fold_case(name), Variable{Text(name), Text(value), validated_value(value)});
}

Variables parse(View block) {
    if (!block.ends_with(View(u"\0\0", 2))) throw FileError(87, "unterminated environment");
    Variables variables;
    for (std::size_t pos = 0; pos < block.size() - 1;) {
        const auto end = block.find(u'\0', pos);
        if (!pos && end == 0 && block.size() == 2) break;
        insert(variables, block.substr(pos, end - pos));
        pos = end + 1;
    }
    return variables;
}

Text encode(const Variables& variables) {
    Text result;
    for (const auto& item : variables) {
        const auto& name = item.second.name;
        const auto& value = item.second.value;
        if (result.size() + name.size() + value.size() + 3 > max_units)
            throw FileError(8, "guest environment too large");
        result += name;
        result += u'=';
        result += value;
        result.push_back(0);
    }
    if (result.empty()) result.push_back(0);
    result.push_back(0);
    return result;
}

template<class T>
std::basic_string<T> read_strings(Memory& memory, Va address, std::size_t limit) {
    std::basic_string<T> block;
    std::array<T, page_size / sizeof(T)> data;
    while (block.size() < limit) {
        // Do not probe a following page after the double terminator.
        const auto left = (page_size - address % page_size) / sizeof(T);
        const auto count = std::min<std::size_t>(limit - block.size(), std::max<Va>(1, left));
        memory.read(address, data.data(), count * sizeof(T));
        for (std::size_t i = 0; i < count; ++i) {
            block.push_back(data[i]);
            if (!data[i] && block.size() >= 2 && !block[block.size() - 2]) return block;
        }
        address += count * sizeof(T);
    }
    throw FileError(206, "environment block too large");
}

Text expand(View source, const FlatIndex& index) {
    Text result;
    while (!source.empty()) {
        auto first = source.find(u'%');
        if (first == source.npos) break;
        auto last = source.find(u'%', first + 1);
        if (last == source.npos) break;
        result += source.substr(0, first);
        const auto* var = index.find(source.substr(first + 1, last - first - 1));
        if (!var) result += source.substr(first, last - first + 1);
        else result += var->value;
        if (result.size() > max_units) throw FileError(8, "expanded environment too large");
        source.remove_prefix(last + 1);
    }
    result += source;
    return result;
}

// Stack-buffered expansion avoiding heap allocation when result fits in 512 units.
struct ExpandedOutput {
    std::array<char16_t, 512> stack;
    Text heap;
    std::size_t size{};
    bool spilled{};

    void append(View part) {
        if (part.empty()) return;
        if (!spilled && size + part.size() <= stack.size()) {
            std::memcpy(stack.data() + size, part.data(), part.size() * 2);
            size += part.size();
            return;
        }
        if (!spilled) {
            heap.reserve(std::max<std::size_t>(stack.size() * 2, size + part.size()));
            heap.assign(stack.data(), size);
            spilled = true;
        }
        heap.append(part.data(), part.size());
        size = heap.size();
    }
    View view() const noexcept { return spilled ? View(heap) : View(stack.data(), size); }
};

void expand_into(View source, const FlatIndex& index, ExpandedOutput& out) {
    while (!source.empty()) {
        const auto first = source.find(u'%');
        if (first == source.npos) break;
        const auto last = source.find(u'%', first + 1);
        if (last == source.npos) break;
        out.append(source.substr(0, first));
        const auto* var = index.find(source.substr(first + 1, last - first - 1));
        if (!var) out.append(source.substr(first, last - first + 1));
        else out.append(var->value);
        if (out.size > max_units) throw FileError(8, "expanded environment too large");
        source.remove_prefix(last + 1);
    }
    out.append(source);
}

Va write_wide_view(Memory& memory, Call& call, View value, bool expanding) {
    const auto need = value.size() + 1;
    if (static_cast<std::uint32_t>(call.arg(2)) < need) return need;
    if (need <= 512) {
        std::array<char16_t, 512> buf;
        if (!value.empty()) std::memcpy(buf.data(), value.data(), value.size() * 2);
        buf[value.size()] = 0;
        memory.write(call.arg(1), buf.data(), need * 2);
    } else {
        memory.check_write(call.arg(1), need * 2);
        memory.write(call.arg(1), value.data(), value.size() * 2);
        memory.write<char16_t>(call.arg(1) + value.size() * 2, 0);
    }
    if (value.empty()) call.error(0);
    return expanding ? need : value.size();
}

Va write_narrow_from_wide(Memory& memory, Call& call, View value, bool known_ascii, bool expanding) {
    if (known_ascii || is_ascii_wide(value.data(), value.size())) {
        const auto need = value.size() + 1;
        if (static_cast<std::uint32_t>(call.arg(2)) < need) return need;
        if (need <= 512) {
            std::array<char, 512> buf;
            for (std::size_t i = 0; i < value.size(); ++i) buf[i] = static_cast<char>(value[i]);
            buf[value.size()] = '\0';
            memory.write(call.arg(1), buf.data(), need);
        } else {
            memory.check_write(call.arg(1), need);
            std::array<char, 512> buf;
            for (std::size_t pos = 0; pos < value.size(); pos += buf.size()) {
                const auto chunk = std::min(buf.size(), value.size() - pos);
                for (std::size_t i = 0; i < chunk; ++i) buf[i] = static_cast<char>(value[pos + i]);
                memory.write(call.arg(1) + pos, buf.data(), chunk);
            }
            memory.write<char>(call.arg(1) + value.size(), '\0');
        }
        if (value.empty()) call.error(0);
        return expanding ? need : value.size();
    }
    const auto narrow = utf8(value);
    const auto need = narrow.size() + 1;
    if (static_cast<std::uint32_t>(call.arg(2)) < need) return need;
    memory.write(call.arg(1), narrow.c_str(), need);
    if (narrow.empty()) call.error(0);
    return expanding ? need : narrow.size();
}

} // namespace

struct Environment::Impl {
    Memory& memory;
    VirtualMemory& vm;
    mutable StripedRWLock rwlock;
    Variables variables;
    FlatIndex index;
    Text block;
    Va parameters{}, current{};
    std::mutex snapshots_mutex;
    std::unordered_map<Va, bool> snapshots;

    Impl(Memory& memory, VirtualMemory& vm) : memory(memory), vm(vm) {}

    template<class T>
    Va allocate(const std::basic_string<T>& data, std::size_t var_count, bool array = false) const {
        // CRT envp contains pointers followed by a null slot and inline
        // strings. Keeping it in a single allocation makes failure atomic.
        const auto prefix = array ? (var_count + 1) * sizeof(Va) : 0;
        const auto bytes = data.size() * sizeof(T);
        const auto ptr = vm.allocate(prefix + bytes, true);
        if (!ptr) throw FileError(8, "guest environment allocation failed");
        try {
            memory.write(ptr + prefix, data.data(), bytes);
            if (array) {
                std::size_t at = 0;
                for (std::size_t i = 0; i < var_count; ++i) {
                    memory.write(ptr + i * sizeof(Va), ptr + prefix + at * sizeof(T));
                    at = data.find(T{}, at) + 1;
                }
            }
        } catch (...) {
            vm.release(ptr);
            throw;
        }
        return ptr;
    }

    void publish(Variables next) {
        auto data = encode(next);
        FlatIndex next_index;
        next_index.rebuild(next);
        auto ptr = allocate(data, next.size());
        try {
            memory.write(parameters + 0x80, ptr);
        } catch (...) {
            vm.release(ptr);
            throw;
        }
        variables.swap(next);
        index.swap(next_index);
        block.swap(data);
        std::swap(ptr, current);
        if (ptr) vm.release(ptr);
    }

    Va invoke(EnvOp op, Call& call) {
        const bool wide = op == EnvOp::GetVarW || op == EnvOp::SetVarW || op == EnvOp::GetStringsW ||
                          op == EnvOp::FreeStringsW || op == EnvOp::ExpandW;
        auto text = [&](unsigned i) {
            auto ptr = call.arg(i);
            if (!ptr) throw FileError(87, "null environment argument");
            return wide ? call.wide(ptr) : utf16(call.narrow(ptr));
        };
        if (op == EnvOp::GetVarW || op == EnvOp::GetVarA) {
            // Read and fold guest argument BEFORE acquiring the read lock.
            const FastName fast(memory, call.arg(0), wide);
            Text slow_name;
            if (!fast.ok) {
                slow_name = text(0);
                validate(slow_name);
            }
            StripedRWLock::ReadGuard guard(rwlock);
            const Variable* found = fast.ok ? index.find_folded(fast.view(), fast.hash)
                                            : index.find(slow_name);
            if (!found) {
                call.error(203);
                return 0;
            }
            if (wide) {
                const auto& data = found->value;
                const auto need = data.size() + 1;
                if (static_cast<std::uint32_t>(call.arg(2)) < need) return need;
                memory.write(call.arg(1), data.c_str(), need * sizeof(char16_t));
                if (data.empty()) call.error(0);
                return data.size();
            }
            const auto& data = found->narrow;
            const auto need = data.size() + 1;
            if (static_cast<std::uint32_t>(call.arg(2)) < need) return need;
            memory.write(call.arg(1), data.c_str(), need);
            if (data.empty()) call.error(0);
            return data.size();
        }
        if (op == EnvOp::ExpandW || op == EnvOp::ExpandA) {
            EnvInput input(memory, call.arg(0), wide);
            const auto src = input.view();
            if (src.find(u'%') == View::npos) {
                return wide ? write_wide_view(memory, call, src, true)
                            : write_narrow_from_wide(memory, call, src, input.ascii, true);
            }
            ExpandedOutput expanded;
            {
                StripedRWLock::ReadGuard guard(rwlock);
                expand_into(src, index, expanded);
            }
            return wide ? write_wide_view(memory, call, expanded.view(), true)
                        : write_narrow_from_wide(memory, call, expanded.view(), false, true);
        }
        if (op == EnvOp::GetStrings || op == EnvOp::GetStringsA || op == EnvOp::GetStringsW) {
            Va ptr = 0;
            {
                StripedRWLock::ReadGuard guard(rwlock);
                ptr = wide ? allocate(block, variables.size()) : allocate(utf8(block), variables.size());
            }
            try {
                std::lock_guard lock(snapshots_mutex);
                snapshots.emplace(ptr, wide);
            } catch (...) {
                vm.release(ptr);
                throw;
            }
            return ptr;
        }
        if (op == EnvOp::FreeStringsA || op == EnvOp::FreeStringsW) {
            std::lock_guard lock(snapshots_mutex);
            const auto it = snapshots.find(call.arg(0));
            if (it == snapshots.end() || it->second != wide || !vm.release(it->first))
                throw FileError(87, "invalid environment pointer");
            snapshots.erase(it);
            return 1;
        }
        // SetEnvironmentVariableW / SetEnvironmentVariableA
        auto name = text(0);
        validate(name);
        auto key = fold_case(name);
        const bool has_value = call.arg(1) != 0;
        Text value;
        std::string narrow;
        if (has_value) {
            value = text(1);
            narrow = validated_value(value);
        }
        StripedRWLock::WriteGuard guard(rwlock);
        auto next = variables;
        if (has_value) {
            next.insert_or_assign(std::move(key), Variable{std::move(name), std::move(value), std::move(narrow)});
        } else if (!next.erase(key)) {
            throw FileError(203, "environment variable absent");
        }
        publish(std::move(next));
        return 1;
    }
};

Environment::Environment(Memory& memory, VirtualMemory& vm) : impl_(std::make_unique<Impl>(memory, vm)) {}
Environment::~Environment() = default;

void Environment::initialize(Va parameters, std::span<const std::string> overrides) {
    StripedRWLock::WriteGuard guard(impl_->rwlock);
    Variables variables;
    if (auto inherited = darwin::inherited_environment()) variables = parse(*inherited);
    else for (auto entry : defaults) insert(variables, entry);
    for (const auto& entry : overrides) insert(variables, utf16(entry));
    impl_->parameters = parameters;
    impl_->publish(std::move(variables));
}

Text Environment::expand_strings(View source) const {
    if (source.find(u'%') == View::npos) return Text(source);
    StripedRWLock::ReadGuard guard(impl_->rwlock);
    return expand(source, impl_->index);
}

std::optional<Text> Environment::get(View name) const {
    StripedRWLock::ReadGuard guard(impl_->rwlock);
    const auto* var = impl_->index.find(name);
    if (!var) return std::nullopt;
    return var->value;
}

Va Environment::crt_array(bool wide) const {
    StripedRWLock::ReadGuard guard(impl_->rwlock);
    return wide ? impl_->allocate(impl_->block, impl_->variables.size(), true)
                : impl_->allocate(utf8(impl_->block), impl_->variables.size(), true);
}

Text Environment::snapshot() const {
    StripedRWLock::ReadGuard guard(impl_->rwlock);
    return impl_->block;
}

Text Environment::read_block(Memory& memory, Va address, bool wide) {
    auto block = wide ? read_strings<char16_t>(memory, address, max_units)
                      : utf16(read_strings<char>(memory, address, 32767));
    return encode(parse(block));
}

bool Environment::supports(std::string_view name) {
    return find_env_op(name) != EnvOp::None;
}

std::optional<Va> Environment::dispatch(std::string_view name, Call& call) {
    const auto op = find_env_op(name);
    if (op == EnvOp::None) return std::nullopt;
    try {
        return impl_->invoke(op, call);
    } catch (const FileError& error) {
        call.error(error.code);
    } catch (const MemoryFault&) {
        call.error(998);
    } catch (const std::bad_alloc&) {
        call.error(8);
    } catch (const std::runtime_error&) {
        call.error(206); // unterminated guest string
    }
    return 0;
}

} // namespace transmute::win64
