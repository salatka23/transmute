#include "win64/media/registry.hpp"

#include <cstring>

namespace transmute::win64::media {
namespace {

constexpr Name advapi = "advapi32.dll";

// A terminated copy of a string in guest memory.
Scratch put(Context& x, std::u16string_view text) {
    Scratch s(x, 2 * text.size() + 2);
    x.memory.write(s, text.data(), 2 * text.size());
    x.memory.write<char16_t>(s + 2 * text.size(), 0);
    return s;
}

} // namespace

RegistryKey::~RegistryKey() {
    if (handle_) x_->system(advapi, "RegCloseKey", handle_);
}

RegistryKey RegistryKey::open(Context& x, Va root, std::u16string_view path) {
    Scratch cell(x, 8);
    if (Dword(x.system(advapi, "RegOpenKeyExW", root, put(x, path), 0, 0x20019, cell))) return {};
    return {x, x.memory.read<Va>(cell)};
}
RegistryKey RegistryKey::create(Context& x, Va root, std::u16string_view path) {
    Scratch cell(x, 8);
    if (Dword(x.system(advapi, "RegCreateKeyExW", root, put(x, path), 0, 0, 0, 0xf003f, 0, cell, 0))) return {};
    return {x, x.memory.read<Va>(cell)};
}
RegistryKey RegistryKey::open(std::u16string_view path) const { return handle_ ? open(*x_, handle_, path) : RegistryKey(); }
bool RegistryKey::erase(Context& x, Va root, std::u16string_view path) {
    return !Dword(x.system(advapi, "RegDeleteTreeW", root, put(x, path)));
}

std::vector<std::u16string> RegistryKey::keys() const {
    std::vector<std::u16string> out;
    if (!handle_) return out;
    Scratch cells(*x_, 1024);
    for (Dword i = 0;; ++i) {
        x_->memory.write<Dword>(cells, 256);
        if (Dword(x_->system(advapi, "RegEnumKeyExW", handle_, i, cells + 8, cells, 0, 0, 0, 0))) return out;
        out.push_back(x_->text(cells + 8, true));
    }
}

std::optional<std::vector<Byte>> RegistryKey::value(std::u16string_view name, Dword type) const {
    if (!handle_) return {};
    Scratch cells(*x_, 16);
    const auto label = put(*x_, name);
    if (Dword(x_->system(advapi, "RegQueryValueExW", handle_, label, 0, cells, 0, cells + 8)) || x_->memory.read<Dword>(cells) != type) return {};
    const auto size = x_->memory.read<Dword>(cells + 8);
    Scratch data(*x_, size + 2);
    if (Dword(x_->system(advapi, "RegQueryValueExW", handle_, label, 0, cells, data, cells + 8))) return {};
    return read_array<Byte>(x_->memory, data, x_->memory.read<Dword>(cells + 8));
}
std::optional<std::u16string> RegistryKey::text(std::u16string_view name) const {
    const auto v = value(name, 1);
    if (!v) return {};
    std::u16string out(v->size() / 2, 0);
    std::memcpy(out.data(), v->data(), 2 * out.size());
    return out.substr(0, out.find(u'\0'));
}
std::optional<std::vector<Byte>> RegistryKey::bytes(std::u16string_view name) const { return value(name, 3); }
std::optional<Dword> RegistryKey::number(std::u16string_view name) const {
    const auto v = value(name, 4);
    if (!v || v->size() < 4) return {};
    Dword out;
    std::memcpy(&out, v->data(), 4);
    return out;
}

void RegistryKey::store(std::u16string_view name, Dword type, const void* data, std::size_t size) const {
    if (!handle_) return;
    Scratch copy(*x_, size + 2);
    x_->memory.write(copy, data, size);
    x_->system(advapi, "RegSetValueExW", handle_, put(*x_, name), 0, type, copy, size);
}
void RegistryKey::set(std::u16string_view name, std::u16string_view text) const {
    const std::u16string whole(text);
    store(name, 1, whole.c_str(), 2 * whole.size() + 2);
}
void RegistryKey::set(std::u16string_view name, std::span<const Byte> bytes) const { store(name, 3, bytes.data(), bytes.size()); }
void RegistryKey::set(std::u16string_view name, Dword number) const { store(name, 4, &number, 4); }

// ---- GUIDs -------------------------------------------------------------

std::u16string guid_text(const Guid& id, bool braces) {
    constexpr int order[] = {3, 2, 1, 0, -1, 5, 4, -1, 7, 6, -1, 8, 9, -1, 10, 11, 12, 13, 14, 15};
    std::u16string out;
    if (braces) out += u'{';
    for (const auto i : order) {
        if (i < 0) out += u'-';
        else for (const int shift : {4, 0}) out += u"0123456789ABCDEF"[id[std::size_t(i)] >> shift & 15];
    }
    if (braces) out += u'}';
    return out;
}
std::optional<Guid> parse_guid(std::u16string_view text) {
    if (text.size() == 38 && text.front() == u'{' && text.back() == u'}') text = text.substr(1, 36);
    if (text.size() != 36) return {};
    constexpr std::size_t order[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    Guid out{};
    std::size_t nibble = 0;
    for (std::size_t i = 0; i < 36; ++i) {
        const auto c = text[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != u'-') return {};
            continue;
        }
        const int v = c >= u'0' && c <= u'9' ? c - u'0' : (c | 32) >= u'a' && (c | 32) <= u'f' ? (c | 32) - u'a' + 10 : -1;
        if (v < 0) return {};
        auto& byte = out[order[nibble / 2]];
        byte = Byte(byte << 4 | v);
        ++nibble;
    }
    return out;
}

} // namespace transmute::win64::media
