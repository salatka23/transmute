#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace transmute::win64::sids {

// The guest's single interactive account, TRANSMUTE\Transmute, and its
// primary group TRANSMUTE\None. The machine authority values are fixed so
// stored security descriptors stay valid across runs.
inline constexpr std::array<std::uint32_t,3> machine{1610612736u,2147483647u,1073741824u};
inline constexpr std::uint32_t user_rid = 1000, none_rid = 513;

// Binary SID (revision 1) with authority 5 (NT) and five subauthorities.
inline constexpr std::array<std::uint8_t,28> account(std::uint32_t rid) {
    std::array<std::uint8_t,28> sid{1,5,0,0,0,0,0,5};
    const std::array<std::uint32_t,5> sub{21,machine[0],machine[1],machine[2],rid};
    for (unsigned i = 0; i < 5; ++i)
        for (unsigned b = 0; b < 4; ++b) sid[8+4*i+b] = static_cast<std::uint8_t>(sub[i] >> (8*b));
    return sid;
}
inline constexpr auto user = account(user_rid);
inline constexpr auto none = account(none_rid);

// The account's interactive logon session (TOKEN_STATISTICS.AuthenticationId).
inline constexpr std::uint32_t logon_id = 0x1f3e1;

// The user's SID as text, which names the key of HKEY_CURRENT_USER.
inline std::u16string user_text() {
    std::u16string text = u"S-1-5-21";
    for (const auto part : {machine[0],machine[1],machine[2],user_rid}) {
        const auto digits = std::to_string(part);
        text += u'-';
        text.append(digits.begin(),digits.end());
    }
    return text;
}

} // namespace transmute::win64::sids
