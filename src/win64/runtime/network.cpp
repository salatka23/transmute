#include "win64/runtime/network.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>

namespace transmute::win64::net {

static_assert(sizeof(sockaddr_storage) == sizeof(HostAddress::bytes));

unsigned wsa_error(int error) {
    switch (error) {
    case 0: return 0;
    case EINTR: return wsa_interrupted;
    case EBADF: return wsa_not_socket;
    case EACCES: case EPERM: return wsa_access;
    case EFAULT: return wsa_fault;
    case EINVAL: return wsa_invalid;
    case EMFILE: case ENFILE: return wsa_too_many;
    case EAGAIN: return wsa_would_block;
    case EINPROGRESS: return wsa_would_block; // a non-blocking connect
    case EALREADY: return wsa_already;
    case ENOTSOCK: return wsa_not_socket;
    case EDESTADDRREQ: return wsa_destination_required;
    case EMSGSIZE: return wsa_message_size;
    case EPROTOTYPE: return wsa_wrong_type;
    case ENOPROTOOPT: return wsa_no_option;
    case EPROTONOSUPPORT: return wsa_no_protocol;
    case ESOCKTNOSUPPORT: return wsa_no_type;
    case EOPNOTSUPP: case ENOTSUP: return wsa_unsupported;
    case EPFNOSUPPORT: return wsa_no_family_protocol;
    case EAFNOSUPPORT: return wsa_no_family;
    case EADDRINUSE: return wsa_in_use;
    case EADDRNOTAVAIL: return wsa_unavailable;
    case ENETDOWN: return wsa_net_down;
    case ENETUNREACH: return wsa_unreachable;
    case ENETRESET: return wsa_net_reset;
    case ECONNABORTED: return wsa_aborted;
    case ECONNRESET: case EPIPE: return wsa_reset;
    case ENOBUFS: case ENOMEM: return wsa_no_buffers;
    case EISCONN: return wsa_connected;
    case ENOTCONN: return wsa_not_connected;
    case ESHUTDOWN: return wsa_shut_down;
    case ETIMEDOUT: return wsa_timed_out;
    case ECONNREFUSED: return wsa_refused;
    case ENAMETOOLONG: return wsa_name_too_long;
    case EHOSTDOWN: return wsa_host_down;
    case EHOSTUNREACH: return wsa_host_unreachable;
    default: return wsa_invalid;
    }
}

// NTSTATUS values documented for the AFD/TDI transport layer.
Dword nt_status(unsigned wsa) {
    switch (wsa) {
    case 0: return 0;
    case wsa_operation_aborted: case wsa_interrupted: return 0xc0000120;  // STATUS_CANCELLED
    case wsa_reset: return 0xc000020d;                // STATUS_CONNECTION_RESET
    case wsa_aborted: return 0xc0000241;              // STATUS_CONNECTION_ABORTED
    case wsa_refused: return 0xc0000236;              // STATUS_CONNECTION_REFUSED
    case wsa_timed_out: return 0xc00000b5;            // STATUS_IO_TIMEOUT
    case wsa_unreachable: return 0xc000023c;          // STATUS_NETWORK_UNREACHABLE
    case wsa_host_unreachable: return 0xc000023d;     // STATUS_HOST_UNREACHABLE
    case wsa_message_size: return 0x80000005;         // STATUS_BUFFER_OVERFLOW
    case wsa_in_use: return 0xc000020a;               // STATUS_ADDRESS_ALREADY_EXISTS
    case wsa_unavailable: return 0xc0000207;          // STATUS_INVALID_ADDRESS_COMPONENT
    case wsa_not_connected: return 0xc0000237;        // STATUS_GRACEFUL_DISCONNECT
    case wsa_shut_down: return 0xc000013b;            // STATUS_LOCAL_DISCONNECT
    case wsa_fault: return 0xc0000005;                // STATUS_ACCESS_VIOLATION
    case wsa_no_buffers: return 0xc000009a;           // STATUS_INSUFFICIENT_RESOURCES
    case wsa_net_down: return 0xc00000c4;             // STATUS_UNEXPECTED_NETWORK_ERROR
    case wsa_not_socket: return 0xc0000008;           // STATUS_INVALID_HANDLE
    default: return 0xc000000d;                       // STATUS_INVALID_PARAMETER
    }
}

unsigned wsa_from_status(Dword status) {
    switch (status) {
    case 0: return 0;
    case 0x103: return wsa_io_incomplete;
    case 0xc0000120: return wsa_operation_aborted;
    case 0xc000020d: case 0xc000013c: return wsa_reset;
    case 0xc0000241: return wsa_aborted;
    case 0xc0000236: return wsa_refused;
    case 0xc00000b5: return wsa_timed_out;
    case 0xc000023c: return wsa_unreachable;
    case 0xc000023d: return wsa_host_unreachable;
    case 0x80000005: return wsa_message_size;
    case 0xc000020a: return wsa_in_use;
    case 0xc0000207: return wsa_unavailable;
    case 0xc0000237: return wsa_not_connected;
    case 0xc000013b: return wsa_shut_down;
    case 0xc0000005: return wsa_fault;
    case 0xc000009a: return wsa_no_buffers;
    case 0xc00000c4: return wsa_net_down;
    case 0xc0000008: return wsa_not_socket;
    default: return wsa_invalid;
    }
}

sockaddr_storage* HostAddress::storage() { return reinterpret_cast<sockaddr_storage*>(bytes.data()); }
const sockaddr* HostAddress::get() const { return reinterpret_cast<const sockaddr*>(bytes.data()); }

unsigned read_address(Memory& memory, Va address, int length, HostAddress& out) {
    out = {};
    if (!address || length < 2) return wsa_fault;
    const auto family = memory.read<Word>(address);
    if (family == af_inet) {
        if (length < int(sockaddr_in_size)) return wsa_fault;
        std::array<std::uint8_t,sockaddr_in_size> guest;
        memory.read(address,guest.data(),guest.size());
        auto* in = reinterpret_cast<sockaddr_in*>(out.storage());
        in->sin_len = sizeof(sockaddr_in);
        in->sin_family = AF_INET;
        std::memcpy(&in->sin_port,guest.data() + 2,2);
        std::memcpy(&in->sin_addr,guest.data() + 4,4);
        out.size = sizeof(sockaddr_in);
        return 0;
    }
    if (family == af_inet6) {
        if (length < int(sockaddr_in6_size)) return wsa_fault;
        std::array<std::uint8_t,sockaddr_in6_size> guest;
        memory.read(address,guest.data(),guest.size());
        auto* in = reinterpret_cast<sockaddr_in6*>(out.storage());
        in->sin6_len = sizeof(sockaddr_in6);
        in->sin6_family = AF_INET6;
        std::memcpy(&in->sin6_port,guest.data() + 2,2);
        std::memcpy(&in->sin6_flowinfo,guest.data() + 4,4);
        std::memcpy(&in->sin6_addr,guest.data() + 8,16);
        std::memcpy(&in->sin6_scope_id,guest.data() + 24,4);
        out.size = sizeof(sockaddr_in6);
        return 0;
    }
    return wsa_no_family;
}

std::string guest_address(const sockaddr* address) {
    std::string bytes;
    if (address->sa_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(address);
        bytes.assign(sockaddr_in_size,'\0');
        bytes[0] = char(af_inet);
        std::memcpy(bytes.data() + 2,&in->sin_port,2);
        std::memcpy(bytes.data() + 4,&in->sin_addr,4);
    } else if (address->sa_family == AF_INET6) {
        const auto* in = reinterpret_cast<const sockaddr_in6*>(address);
        bytes.assign(sockaddr_in6_size,'\0');
        bytes[0] = char(af_inet6);
        std::memcpy(bytes.data() + 2,&in->sin6_port,2);
        std::memcpy(bytes.data() + 4,&in->sin6_flowinfo,4);
        std::memcpy(bytes.data() + 8,&in->sin6_addr,16);
        std::memcpy(bytes.data() + 24,&in->sin6_scope_id,4);
    }
    return bytes;
}

unsigned write_address(Memory& memory, Va address, Va length, const std::string& bytes) {
    if (!address || !length) return wsa_fault;
    const auto capacity = memory.read<std::int32_t>(length);
    if (capacity < 0 || std::size_t(capacity) < bytes.size()) return wsa_fault;
    memory.check_write(length,4);
    memory.write(address,bytes.data(),bytes.size());
    memory.write<std::int32_t>(length,std::int32_t(bytes.size()));
    return 0;
}

std::string format_ipv4(const std::uint8_t* b) {
    return std::to_string(b[0]) + '.' + std::to_string(b[1]) + '.' + std::to_string(b[2]) + '.' +
           std::to_string(b[3]);
}

// RFC 5952: lowercase hex, the longest run of two or more zero groups
// (first on a tie) becomes "::", and IPv4-mapped addresses keep a dotted tail.
std::string format_ipv6(const std::uint8_t* b) {
    std::array<unsigned,8> group;
    for (int i = 0; i < 8; ++i) group[i] = (unsigned(b[2*i]) << 8) | b[2*i+1];
    const bool mapped = !group[0] && !group[1] && !group[2] && !group[3] && !group[4] && group[5] == 0xffff;
    const int count = mapped ? 6 : 8;
    int best = -1, best_length = 0;
    for (int i = 0; i < count;) {
        if (group[i]) { ++i; continue; }
        int j = i;
        while (j < count && !group[j]) ++j;
        if (j - i > best_length && j - i >= 2) { best = i; best_length = j - i; }
        i = j;
    }
    std::string text;
    char hex[8];
    for (int i = 0; i < count;) {
        if (i == best) {
            text += "::";
            i += best_length;
            continue;
        }
        if (!text.empty() && text.back() != ':') text += ':';
        std::snprintf(hex,sizeof hex,"%x",group[i]);
        text += hex;
        ++i;
    }
    if (mapped) {
        if (!text.empty() && text.back() != ':') text += ':';
        text += format_ipv4(b + 12);
    }
    return text;
}

bool parse_ipv4(std::string_view text, std::array<std::uint8_t,4>& out) {
    int part = 0;
    std::size_t i = 0;
    while (part < 4) {
        if (i >= text.size() || text[i] < '0' || text[i] > '9') return false;
        unsigned value = 0, digits = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            value = value * 10 + unsigned(text[i++] - '0');
            if (++digits > 3 || value > 255) return false;
        }
        out[part++] = std::uint8_t(value);
        if (part < 4) {
            if (i >= text.size() || text[i] != '.') return false;
            ++i;
        }
    }
    return i == text.size();
}

// inet_addr accepts one to four parts in decimal, octal (leading 0) or hex
// (0x), the last part filling the remaining bytes, optionally followed by
// whitespace.
bool parse_ipv4_classic(std::string_view text, std::array<std::uint8_t,4>& out) {
    std::array<std::uint64_t,4> parts{};
    int count = 0;
    std::size_t i = 0;
    for (;;) {
        if (count == 4 || i >= text.size()) return false;
        std::uint64_t value = 0;
        unsigned base = 10;
        if (text[i] == '0') {
            base = 8;
            ++i;
            if (i < text.size() && (text[i] == 'x' || text[i] == 'X')) { base = 16; ++i; }
        } else if (text[i] < '1' || text[i] > '9') return false;
        while (i < text.size()) {
            const char ch = text[i];
            unsigned digit;
            if (ch >= '0' && ch <= '9') digit = unsigned(ch - '0');
            else if (base == 16 && ch >= 'a' && ch <= 'f') digit = unsigned(ch - 'a' + 10);
            else if (base == 16 && ch >= 'A' && ch <= 'F') digit = unsigned(ch - 'A' + 10);
            else break;
            if (digit >= base) return false;
            value = value * base + digit;
            if (value > 0xffffffffu) return false;
            ++i;
        }
        parts[count++] = value;
        if (i < text.size() && text[i] == '.') { ++i; continue; }
        break;
    }
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    if (i != text.size()) return false;
    std::uint64_t address = 0;
    const std::uint64_t limits[]{0xffffffffu,0xffffffu,0xffffu,0xffu};
    for (int k = 0; k < count - 1; ++k) {
        if (parts[k] > 255) return false;
        address |= parts[k] << (24 - 8*k);
    }
    if (parts[count-1] > limits[count-1]) return false;
    address |= parts[count-1];
    for (int k = 0; k < 4; ++k) out[k] = std::uint8_t(address >> (24 - 8*k));
    return true;
}

bool parse_ipv6(std::string_view text, std::array<std::uint8_t,16>& out) {
    std::array<unsigned,8> group{};
    int count = 0, gap = -1;
    std::size_t i = 0;
    if (text.starts_with("::")) { gap = 0; i = 2; }
    else if (text.starts_with(":")) return false;
    while (i < text.size()) {
        if (count == 8) return false;
        // A dotted IPv4 tail occupies the last two groups.
        const auto rest = text.substr(i);
        if (rest.find('.') != rest.npos && rest.find(':') == rest.npos) {
            std::array<std::uint8_t,4> v4;
            if (count > 6 || !parse_ipv4(rest,v4)) return false;
            group[count++] = (unsigned(v4[0]) << 8) | v4[1];
            group[count++] = (unsigned(v4[2]) << 8) | v4[3];
            i = text.size();
            break;
        }
        unsigned value = 0, digits = 0;
        while (i < text.size() && std::isxdigit(static_cast<unsigned char>(text[i]))) {
            const char ch = text[i++];
            value = value * 16 + unsigned(ch <= '9' ? ch - '0' : (ch | 0x20) - 'a' + 10);
            if (++digits > 4) return false;
        }
        if (!digits) return false;
        group[count++] = value;
        if (i == text.size()) break;
        if (text[i] != ':') return false;
        ++i;
        if (i < text.size() && text[i] == ':') {
            if (gap >= 0) return false;
            gap = count;
            ++i;
        } else if (i == text.size()) return false;
    }
    if (gap < 0 && count != 8) return false;
    if (gap >= 0 && count == 8) return false;
    std::array<unsigned,8> full{};
    if (gap >= 0) {
        for (int k = 0; k < gap; ++k) full[k] = group[k];
        const int tail = count - gap;
        for (int k = 0; k < tail; ++k) full[8 - tail + k] = group[gap + k];
    } else full = group;
    for (int k = 0; k < 8; ++k) {
        out[2*k] = std::uint8_t(full[k] >> 8);
        out[2*k+1] = std::uint8_t(full[k]);
    }
    return true;
}

} // namespace transmute::win64::net
