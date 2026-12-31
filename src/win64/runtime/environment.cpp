#include "win64/runtime/environment.hpp"

#include "win64/abi/call.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>

namespace transmute::win64 {
namespace {

using Text = std::u16string;
using View = std::u16string_view;
struct Variable { Text name, value; std::string narrow; };
using Variables = std::map<Text, Variable, std::less<>>;
constexpr std::size_t max_units = Environment::max_block_units;
constexpr std::size_t max_variable = 32767;
constexpr std::string_view names[] = {
    "GetEnvironmentVariableW", "GetEnvironmentVariableA", "SetEnvironmentVariableW", "SetEnvironmentVariableA",
    "GetEnvironmentStrings", "GetEnvironmentStringsA", "GetEnvironmentStringsW",
    "FreeEnvironmentStringsA", "FreeEnvironmentStringsW", "ExpandEnvironmentStringsA", "ExpandEnvironmentStringsW"
};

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

auto lookup(const Variables& variables, View name) {
    std::array<char16_t, 64> key;
    if (name.size() > key.size()) return variables.find(fold_case(name));
    for (std::size_t i = 0; i < name.size(); ++i) {
        const auto ch = name[i];
        if (ch >= 128) return variables.find(fold_case(name));
        key[i] = ch >= u'A' && ch <= u'Z' ? ch + 32 : ch;
    }
    return variables.find(View(key.data(), name.size()));
}

// Most names, unlike values, fit on a single page and in this buffer.
// Fall back to the ordinary reader for longer names and UTF-8 decoding.
std::optional<View> short_name(Memory& memory, Va address, bool wide, std::array<char16_t,64>& name) {
    if (!address) return std::nullopt;
    const auto left = page_size - address % page_size;
    if (wide) {
        const auto count = std::min<std::size_t>(name.size(),left/2);
        if (!count) return std::nullopt;
        memory.read(address,name.data(),count*2);
        if (const auto* end = std::char_traits<char16_t>::find(name.data(),count,0))
            return View(name.data(),end-name.data());
        return std::nullopt;
    }
    std::array<unsigned char,64> bytes;
    const auto count = std::min<std::size_t>(bytes.size(),left);
    memory.read(address,bytes.data(),count);
    for (std::size_t i = 0; i < count; ++i) {
        if (bytes[i] >= 128) return std::nullopt;
        if (!bytes[i]) return View(name.data(),i);
        name[i] = bytes[i];
    }
    return std::nullopt;
}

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

Text expand(View source, const Variables& variables) {
    Text result;
    while (!source.empty()) {
        auto first = source.find(u'%');
        if (first == source.npos) break;
        auto last = source.find(u'%', first + 1);
        if (last == source.npos) break;
        result += source.substr(0, first);
        auto it = lookup(variables, source.substr(first + 1, last - first - 1));
        if (it == variables.end()) result += source.substr(first, last - first + 1);
        else result += it->second.value;
        if (result.size() > max_units) throw FileError(8, "expanded environment too large");
        source.remove_prefix(last + 1);
    }
    result += source;
    return result;
}

} // namespace

struct Environment::Impl {
    Memory& memory;
    VirtualMemory& vm;
    mutable std::mutex mutex;
    Variables variables;
    Text block;
    Va parameters{}, current{};
    std::map<Va, bool> snapshots;

    Impl(Memory& memory, VirtualMemory& vm) : memory(memory), vm(vm) {}

    template<class T>
    Va allocate(const std::basic_string<T>& data, bool array = false) const {
        // CRT envp contains pointers followed by a null slot and inline
        // strings. Keeping it in a single allocation makes failure atomic.
        const auto prefix = array ? (variables.size() + 1) * sizeof(Va) : 0;
        const auto bytes = data.size() * sizeof(T);
        const auto ptr = vm.allocate(prefix + bytes, true);
        if (!ptr) throw FileError(8, "guest environment allocation failed");
        try {
            memory.write(ptr + prefix, data.data(), bytes);
            if (array) {
                std::size_t at = 0;
                for (std::size_t i = 0; i < variables.size(); ++i) {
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
        auto ptr = allocate(data);
        try {
            memory.write(parameters + 0x80, ptr);
        } catch (...) {
            vm.release(ptr);
            throw;
        }
        variables.swap(next);
        block.swap(data);
        std::swap(ptr, current);
        if (ptr) vm.release(ptr);
    }

    Va invoke(std::string_view service, Call& call) {
        const bool wide = service.ends_with('W');
        auto text = [&](unsigned i) {
            auto ptr = call.arg(i);
            if (!ptr) throw FileError(87, "null environment argument");
            return wide ? call.wide(ptr) : utf16(call.narrow(ptr));
        };
        std::lock_guard lock(mutex);
        if (service.starts_with("GetEnvironmentStrings")) {
            auto ptr = wide ? allocate(block) : allocate(utf8(block));
            try { snapshots.emplace(ptr, wide); }
            catch (...) { vm.release(ptr); throw; }
            return ptr;
        }
        if (service.starts_with("FreeEnvironmentStrings")) {
            auto it = snapshots.find(call.arg(0));
            if (it == snapshots.end() || it->second != wide || !vm.release(it->first))
                throw FileError(87, "invalid environment pointer");
            snapshots.erase(it);
            return 1;
        }
        if (service.starts_with("SetEnvironmentVariable")) {
            auto name = text(0);
            validate(name);
            auto key = fold_case(name);
            auto next = variables;
            if (call.arg(1)) {
                auto value = text(1);
                auto narrow = validated_value(value);
                next.insert_or_assign(std::move(key), Variable{std::move(name), std::move(value), std::move(narrow)});
            } else if (!next.erase(key)) throw FileError(203, "environment variable absent");
            publish(std::move(next));
            return 1;
        }
        const bool expanding = service.starts_with("ExpandEnvironmentStrings");
        auto copy = [&](const auto& data) -> Va {
            const auto need = data.size() + 1;
            if (static_cast<std::uint32_t>(call.arg(2)) < need) return need;
            memory.write(call.arg(1), data.c_str(), need * sizeof(data[0]));
            if (data.empty()) call.error(0);
            return expanding ? need : data.size();
        };
        if (expanding) {
            const auto value = expand(text(0), variables);
            return wide ? copy(value) : copy(utf8(value));
        }
        std::array<char16_t,64> local;
        const auto captured = short_name(memory,call.arg(0),wide,local);
        const auto storage = captured ? Text{} : text(0);
        const auto name = captured.value_or(storage);
        validate(name);
        const auto found = lookup(variables, name);
        if (found == variables.end()) {
            call.error(203);
            return 0;
        }
        return wide ? copy(found->second.value) : copy(found->second.narrow);
    }
};

Environment::Environment(Memory& memory, VirtualMemory& vm) : impl_(std::make_unique<Impl>(memory, vm)) {}
Environment::~Environment() = default;

void Environment::initialize(Va parameters, std::span<const std::string> overrides) {
    std::lock_guard lock(impl_->mutex);
    Variables variables;
    if (auto inherited = darwin::inherited_environment()) variables = parse(*inherited);
    else for (auto entry : defaults) insert(variables, entry);
    for (const auto& entry : overrides) insert(variables, utf16(entry));
    impl_->parameters = parameters;
    impl_->publish(std::move(variables));
}

Text Environment::expand_strings(View source) const {
    std::lock_guard lock(impl_->mutex);
    return expand(source,impl_->variables);
}

std::optional<Text> Environment::get(View name) const {
    std::lock_guard lock(impl_->mutex);
    auto it = lookup(impl_->variables, name);
    if (it == impl_->variables.end()) return std::nullopt;
    return it->second.value;
}

Va Environment::crt_array(bool wide) const {
    std::lock_guard lock(impl_->mutex);
    return wide ? impl_->allocate(impl_->block, true) : impl_->allocate(utf8(impl_->block), true);
}

Text Environment::snapshot() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->block;
}

Text Environment::read_block(Memory& memory, Va address, bool wide) {
    auto block = wide ? read_strings<char16_t>(memory, address, max_units)
                      : utf16(read_strings<char>(memory, address, 32767));
    return encode(parse(block));
}

bool Environment::supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> Environment::dispatch(std::string_view name, Call& call) {
    if (!supports(name)) return std::nullopt;
    try {
        return impl_->invoke(name, call);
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
