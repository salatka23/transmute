#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The text forms of binary data that CryptBinaryToString and
// CryptStringToBinary convert between.
namespace transmute::win64::crypt {

// Base64, in lines of 64 characters when `wrap` is set.
std::string base64(std::span<const std::uint8_t> data, bool wrap, std::string_view newline);
// Reads up to the first padded group; whitespace is ignored and the padding
// of the last group may be missing altogether.
std::optional<std::vector<std::uint8_t>> unbase64(std::string_view text);
// Base64 between "-----BEGIN x-----" and "-----END y-----"; `skipped`
// receives the number of characters before the header.
std::optional<std::vector<std::uint8_t>> unarmor(std::string_view text, std::size_t* skipped = nullptr);

} // namespace transmute::win64::crypt
