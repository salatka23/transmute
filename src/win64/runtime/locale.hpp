#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;

// The guest prefix has a deterministic English (US), UTF-8 profile, which
// programs change with SetLocaleInfo. Never use Darwin's process locale.
class Locale {
public:
    static bool supports(std::string_view name);
    static std::optional<Va> dispatch(std::string_view name, Call& call);

    // What the user changed of user_formats, which the registry keeps.
    using Reader = std::function<std::map<std::u16string,std::u16string>()>;
    static void bind(Reader reader); // reads the key by folded names, once
    static void change(unsigned type, std::u16string value);
};

} // namespace transmute::win64
