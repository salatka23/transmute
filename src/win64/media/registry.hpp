#pragma once

#include "win64/media/core.hpp"

namespace transmute::win64::media {

// A key of the guest registry. An empty one reads as nothing.
class RegistryKey {
    Context* x_{};
    Va handle_{};
    RegistryKey(Context& x, Va handle) : x_(&x), handle_(handle) {}
public:
    static constexpr Va classes = 0xffffffff80000000, user = 0xffffffff80000001, machine = 0xffffffff80000002;

    RegistryKey() = default;
    RegistryKey(RegistryKey&& o) noexcept : x_(o.x_), handle_(std::exchange(o.handle_, 0)) {}
    RegistryKey& operator=(RegistryKey&& o) noexcept {
        std::swap(x_, o.x_);
        std::swap(handle_, o.handle_);
        return *this;
    }
    ~RegistryKey();
    explicit operator bool() const { return handle_ != 0; }

    static RegistryKey open(Context& x, Va root, std::u16string_view path);
    static RegistryKey create(Context& x, Va root, std::u16string_view path);
    RegistryKey open(std::u16string_view path) const;
    static bool erase(Context& x, Va root, std::u16string_view path); // with all below it

    std::vector<std::u16string> keys() const;
    std::optional<std::u16string> text(std::u16string_view name) const;
    std::optional<std::vector<Byte>> bytes(std::u16string_view name) const;
    std::optional<Dword> number(std::u16string_view name) const;
    void set(std::u16string_view name, std::u16string_view text) const;
    void set(std::u16string_view name, std::span<const Byte> bytes) const;
    void set(std::u16string_view name, Dword number) const;
private:
    std::optional<std::vector<Byte>> value(std::u16string_view name, Dword type) const;
    void store(std::u16string_view name, Dword type, const void* data, std::size_t size) const;
};

std::u16string guid_text(const Guid& id, bool braces = true);
std::optional<Guid> parse_guid(std::u16string_view text); // with or without braces

} // namespace transmute::win64::media
