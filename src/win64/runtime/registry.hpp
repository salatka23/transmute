#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;
class Files;

// HKEY handles are local to one guest process. Key/value storage is private
// to the prefix and shared with other processes using that same prefix.
class Registry {
public:
    using Expand = std::function<std::u16string(std::u16string_view)>;
    explicit Registry(Files& files, Expand expand = {});
    ~Registry();
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
