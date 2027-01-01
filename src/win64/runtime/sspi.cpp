#include "win64/runtime/sspi.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/digest.hpp"
#include "win64/runtime/sids.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// NTLM follows [MS-NLMP]: NEGOTIATE, CHALLENGE and AUTHENTICATE messages,
// the NTLMv2 response (3.3.2), extended session security keys (3.4.5) and
// the signature and sealing of messages (3.4.4).
namespace transmute::win64 {
namespace {

using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;
using Dword = std::uint32_t;
using Text = std::string_view;

constexpr Dword sec_ok = 0, continue_needed = 0x00090312, invalid_handle = 0x80090301u,
                unsupported = 0x80090302u, not_found = 0x80090305u, invalid_token = 0x80090308u,
                logon_denied = 0x8009030cu, message_altered = 0x8009030fu, out_of_sequence = 0x80090310u,
                buffer_too_small = 0x80090321u, insufficient_memory = 0x80090300u, internal_error = 0x80090304u,
                no_credentials = 0x8009030eu;

constexpr std::string_view user_name = "Transmute", domain_name = "TRANSMUTE";

// NTLMSSP_NEGOTIATE_* flags.
constexpr Dword f_unicode = 0x1, f_oem = 0x2, f_request_target = 0x4, f_sign = 0x10, f_seal = 0x20,
                f_ntlm = 0x200, f_always_sign = 0x8000, f_target_server = 0x20000, f_ess = 0x80000,
                f_target_info = 0x800000, f_version = 0x2000000, f_128 = 0x20000000, f_key_exch = 0x40000000,
                f_56 = 0x80000000;

// ISC_REQ_*/ASC_REQ_* bits that map to the same returned attributes.
constexpr Dword req_delegate = 0x1, req_mutual = 0x2, req_replay = 0x4, req_sequence = 0x8,
                req_confidentiality = 0x10, req_allocate = 0x100, req_connection = 0x800,
                req_integrity = 0x10000;

struct Package {
    const char16_t* name;
    const char16_t* comment;
    Dword capabilities;
    std::uint16_t rpc;
    Dword max_token;
};
// SECPKG_FLAG_* capabilities.
constexpr Dword caps_ntlm = 0x1 | 0x2 | 0x4 | 0x10 | 0x20 | 0x100 | 0x200 | 0x800 | 0x2000;
constexpr Dword caps_negotiate = 0x1 | 0x2 | 0x10 | 0x20 | 0x80 | 0x100 | 0x200 | 0x800 | 0x1000 | 0x2000;
constexpr std::array<Package, 2> packages{{
    {u"Negotiate", u"Microsoft Package Negotiator", caps_negotiate, 9, 48256},
    {u"NTLM", u"NTLM Security Package", caps_ntlm, 10, 2888},
}};

std::u16string fold(std::u16string text) {
    for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch -= 32;
    return text;
}
std::u16string widen(std::string_view text) { return {text.begin(), text.end()}; }
Bytes utf16le(const std::u16string& text) {
    Bytes out(text.size() * 2);
    std::memcpy(out.data(), text.data(), out.size());
    return out;
}
std::u16string from_utf16le(View bytes) {
    std::u16string text(bytes.size() / 2, u'\0');
    std::memcpy(text.data(), bytes.data(), text.size() * 2);
    return text;
}
void put16(Bytes& out, std::size_t at, std::uint16_t v) { std::memcpy(out.data() + at, &v, 2); }
void put32(Bytes& out, std::size_t at, Dword v) { std::memcpy(out.data() + at, &v, 4); }
Dword get32(View v, std::size_t at) { Dword x; std::memcpy(&x, v.data() + at, 4); return x; }
std::uint16_t get16(View v, std::size_t at) { std::uint16_t x; std::memcpy(&x, v.data() + at, 2); return x; }
Bytes concat(std::initializer_list<View> parts) {
    Bytes out;
    for (auto part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}
Bytes random_bytes(std::size_t n) {
    Bytes out(n);
    arc4random_buf(out.data(), n);
    return out;
}
std::uint64_t now_filetime() {
    using Tick = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;
    return 116444736000000000ULL + std::chrono::duration_cast<Tick>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// RC4 keystream with state kept across messages, as NTLM sealing requires.
class Rc4 {
    std::array<std::uint8_t, 256> s_{};
    std::uint8_t i_{}, j_{};
public:
    Rc4() = default;
    explicit Rc4(View key) {
        for (unsigned k = 0; k < 256; ++k) s_[k] = std::uint8_t(k);
        std::uint8_t j = 0;
        for (unsigned k = 0; k < 256; ++k) {
            j = std::uint8_t(j + s_[k] + key[k % key.size()]);
            std::swap(s_[k], s_[j]);
        }
    }
    void apply(std::span<std::uint8_t> data) {
        for (auto& byte : data) {
            i_ = std::uint8_t(i_ + 1);
            j_ = std::uint8_t(j_ + s_[i_]);
            std::swap(s_[i_], s_[j_]);
            byte ^= s_[std::uint8_t(s_[i_] + s_[j_])];
        }
    }
};

Bytes md5(View data) { return digest(0x8003, data); }

// NTOWFv2(password, user, domain) = HMAC_MD5(MD4(UNICODE(password)), UNICODE(upper(user) + domain)).
Bytes ntowf2(const std::u16string& password, const std::u16string& user, const std::u16string& domain) {
    return hmac_md5(md4(utf16le(password)), utf16le(fold(user) + domain));
}

Bytes key_from(View session, const char* constant) {
    return md5(concat({session, View(reinterpret_cast<const std::uint8_t*>(constant), std::strlen(constant) + 1)}));
}

// A security buffer field {Len, MaxLen, Offset} in a message.
View field(View message, std::size_t at) {
    if (at + 8 > message.size()) throw Dword{invalid_token};
    const std::size_t length = get16(message, at), offset = get32(message, at + 4);
    if (offset > message.size() || length > message.size() - offset) throw Dword{invalid_token};
    return message.subspan(offset, length);
}

struct Identity {
    std::u16string user, domain, password;
    bool explicit_identity{};
};

struct Credential {
    const Package* package{};
    Dword use{};
    Identity identity;
};

struct Context {
    const Package* package{};
    bool server{};
    int state{}; // client: 1 negotiate sent; server: 1 challenge sent; 2 complete
    Dword flags{}, attributes{};
    Identity identity;
    Bytes negotiate, challenge, server_challenge;
    Bytes session_key;
    Bytes sign_out, sign_in;
    Rc4 seal_out, seal_in;
    Dword sequence_out{}, sequence_in{};
    std::u16string peer_user, peer_domain;
};

} // namespace

struct SecurityPackages::Impl {
    VirtualMemory& vm;
    const std::uint64_t logon_time;
    std::map<Va, Credential> credentials;
    std::map<Va, Context> contexts;
    Va next{0x1d0000};

    Impl(VirtualMemory& memory, std::uint64_t started) : vm(memory), logon_time(started) {}

    Va handle() { return next++; }

    Va allocate(std::size_t size) {
        const auto address = vm.allocate(std::max<std::size_t>(size, 1), true);
        if (!address) throw Dword{insufficient_memory};
        return address;
    }

    static const Package* find_package(const std::u16string& name) {
        const auto wanted = fold(name);
        for (const auto& package : packages) if (fold(package.name) == wanted) return &package;
        return nullptr;
    }

    std::u16string text(Call& c, Va address, bool wide) {
        if (!address) return {};
        if (wide) return c.wide(address, 4096);
        const auto narrow = c.narrow(address, 4096);
        return {narrow.begin(), narrow.end()};
    }

    // SecPkgInfo{A,W} records with their strings in one block.
    Va package_infos(Call& c, std::span<const Package* const> list, bool wide) {
        const std::size_t unit = wide ? 2 : 1;
        std::size_t size = 32 * list.size();
        for (auto* package : list)
            size += (std::char_traits<char16_t>::length(package->name) + 1 + std::char_traits<char16_t>::length(package->comment) + 1) * unit;
        const auto block = allocate(size);
        auto strings = block + 32 * list.size();
        auto put = [&](const char16_t* value) {
            const auto at = strings;
            const std::u16string textual(value);
            if (wide) c.memory.write(at, textual.c_str(), (textual.size() + 1) * 2);
            else {
                const std::string narrow(textual.begin(), textual.end());
                c.memory.write(at, narrow.c_str(), narrow.size() + 1);
            }
            strings += (textual.size() + 1) * unit;
            return at;
        };
        for (std::size_t i = 0; i < list.size(); ++i) {
            const auto record = block + 32 * i;
            c.memory.write<Dword>(record, list[i]->capabilities);
            c.memory.write<std::uint16_t>(record + 4, 1);
            c.memory.write<std::uint16_t>(record + 6, list[i]->rpc);
            c.memory.write<Dword>(record + 8, list[i]->max_token);
            c.memory.write<Va>(record + 16, put(list[i]->name));
            c.memory.write<Va>(record + 24, put(list[i]->comment));
        }
        return block;
    }

    // SEC_WINNT_AUTH_IDENTITY{_A,_W} and SEC_WINNT_AUTH_IDENTITY_EX.
    Identity identity(Call& c, Va data) {
        Identity id;
        if (!data) {
            id.user = widen(user_name);
            id.domain = widen(domain_name);
            return id;
        }
        auto& m = c.memory;
        Va base = data;
        if (m.read<Dword>(data) == 0x200) base = data + 8; // SEC_WINNT_AUTH_IDENTITY_VERSION
        const auto flags = m.read<Dword>(base + 44);
        const bool wide = flags & 2;
        auto read = [&](std::size_t at) {
            const auto address = m.read<Va>(base + at);
            const auto length = m.read<Dword>(base + at + 8);
            if (!address) return std::u16string{};
            if (wide) {
                std::u16string value(length, u'\0');
                if (length) m.read(address, value.data(), length * 2);
                return value;
            }
            std::string value(length, '\0');
            if (length) m.read(address, value.data(), length);
            return std::u16string(value.begin(), value.end());
        };
        id.user = read(0);
        id.domain = read(16);
        id.password = read(32);
        id.explicit_identity = true;
        if (id.user.empty()) { id.user = widen(user_name); id.domain = widen(domain_name); id.explicit_identity = false; }
        return id;
    }

    // Token output: the first SECBUFFER_TOKEN of a SecBufferDesc, allocated
    // when ISC_REQ_ALLOCATE_MEMORY asks for it.
    void put_token(Call& c, Va desc, View token, bool allocate_memory) {
        auto& m = c.memory;
        if (!desc) { if (!token.empty()) throw Dword{buffer_too_small}; return; }
        const auto count = m.read<Dword>(desc + 4);
        const auto buffers = m.read<Va>(desc + 8);
        for (Dword i = 0; i < count; ++i) {
            const auto buffer = buffers + 16 * Va(i);
            if ((m.read<Dword>(buffer + 4) & 0xfff) != 2) continue;
            if (allocate_memory) {
                const auto block = token.empty() ? 0 : allocate(token.size());
                if (block) m.write(block, token.data(), token.size());
                m.write<Va>(buffer + 8, block);
            } else if (!token.empty()) {
                if (m.read<Dword>(buffer) < token.size()) throw Dword{buffer_too_small};
                if (!m.read<Va>(buffer + 8)) throw Dword{internal_error};
                m.write(m.read<Va>(buffer + 8), token.data(), token.size());
            }
            m.write<Dword>(buffer, Dword(token.size()));
            return;
        }
        if (!token.empty()) throw Dword{buffer_too_small};
    }

    static Bytes input_token(Call& c, Va desc) {
        auto& m = c.memory;
        if (!desc) return {};
        const auto count = m.read<Dword>(desc + 4);
        const auto buffers = m.read<Va>(desc + 8);
        for (Dword i = 0; i < count; ++i) {
            const auto buffer = buffers + 16 * Va(i);
            if ((m.read<Dword>(buffer + 4) & 0xfff) != 2) continue;
            Bytes data(m.read<Dword>(buffer));
            if (!data.empty()) m.read(m.read<Va>(buffer + 8), data.data(), data.size());
            return data;
        }
        return {};
    }

    static Bytes header(Dword type, std::size_t size) {
        Bytes out(size);
        std::memcpy(out.data(), "NTLMSSP", 8);
        put32(out, 8, type);
        return out;
    }
    static void version(Bytes& out, std::size_t at) {
        // Windows 10.0 build 19041, NTLMSSP_REVISION_W2K3.
        out[at] = 10; out[at + 1] = 0; put16(out, at + 2, 19041); out[at + 7] = 15;
    }
    static void append(Bytes& out, std::size_t at, View value) {
        put16(out, at, std::uint16_t(value.size()));
        put16(out, at + 2, std::uint16_t(value.size()));
        put32(out, at + 4, Dword(out.size()));
        out.insert(out.end(), value.begin(), value.end());
    }
    static void check(View message, Dword type) {
        if (message.size() < 12 || std::memcmp(message.data(), "NTLMSSP", 8) || get32(message, 8) != type)
            throw Dword{invalid_token};
    }

    static Dword supported(Dword requested) {
        Dword flags = f_ntlm | f_always_sign | f_ess | f_version | f_128 | f_key_exch | f_56 | f_sign | f_seal;
        flags &= requested | f_ntlm | f_version;
        flags |= requested & f_unicode ? f_unicode : f_oem;
        return flags;
    }

    Dword context_attributes(Dword requested, bool server) const {
        Dword result = requested & (req_delegate | req_mutual | req_replay | req_sequence | req_confidentiality |
                                    req_allocate | req_connection | req_integrity);
        // Server-side ASC_RET_CONNECTION and ASC_RET_INTEGRITY use other bits.
        if (server) {
            result &= ~(req_connection | req_integrity);
            if (requested & req_connection) result |= 0x800;
            if (requested & 0x20000) result |= 0x20000; // ASC_REQ_INTEGRITY
        }
        return result;
    }

    void derive_keys(Context& ctx) {
        const auto& key = ctx.session_key;
        const auto client_sign = key_from(key, "session key to client-to-server signing key magic constant");
        const auto server_sign = key_from(key, "session key to server-to-client signing key magic constant");
        const auto client_seal = key_from(key, "session key to client-to-server sealing key magic constant");
        const auto server_seal = key_from(key, "session key to server-to-client sealing key magic constant");
        ctx.sign_out = ctx.server ? server_sign : client_sign;
        ctx.sign_in = ctx.server ? client_sign : server_sign;
        ctx.seal_out = Rc4(ctx.server ? server_seal : client_seal);
        ctx.seal_in = Rc4(ctx.server ? client_seal : server_seal);
        ctx.state = 2;
    }

    // ---- client

    Bytes negotiate_message(Context& ctx, Dword requested) {
        Dword flags = f_unicode | f_oem | f_request_target | f_ntlm | f_always_sign | f_ess | f_version | f_128 |
                      f_key_exch | f_56;
        if (requested & (req_integrity | req_replay | req_sequence)) flags |= f_sign;
        if (requested & req_confidentiality) flags |= f_seal | f_sign;
        // Flags, empty DomainNameFields and WorkstationFields, Version.
        auto out = header(1, 40);
        put32(out, 12, flags);
        put32(out, 20, 40);
        put32(out, 28, 40);
        version(out, 32);
        ctx.flags = flags;
        ctx.negotiate = out;
        return out;
    }

    Bytes authenticate_message(Context& ctx, View challenge) {
        check(challenge, 2);
        if (challenge.size() < 48) throw Dword{invalid_token};
        const auto flags = get32(challenge, 20);
        const Bytes server_challenge(challenge.begin() + 24, challenge.begin() + 32);
        const auto target_info = flags & f_target_info ? field(challenge, 40) : View{};
        ctx.flags = flags;
        // The timestamp from the server's AV pairs when present.
        std::uint64_t timestamp = now_filetime();
        for (std::size_t at = 0; at + 4 <= target_info.size();) {
            const auto id = get16(target_info, at), length = get16(target_info, at + 2);
            if (!id || at + 4 + length > target_info.size()) break;
            if (id == 7 && length == 8) std::memcpy(&timestamp, target_info.data() + at + 4, 8);
            at += 4 + length;
        }
        const auto key = ntowf2(ctx.identity.password, ctx.identity.user, ctx.identity.domain);
        const auto client_challenge = random_bytes(8);
        Bytes temp{1, 1, 0, 0, 0, 0, 0, 0};
        temp.resize(16);
        std::memcpy(temp.data() + 8, &timestamp, 8);
        temp.insert(temp.end(), client_challenge.begin(), client_challenge.end());
        temp.insert(temp.end(), 4, 0);
        temp.insert(temp.end(), target_info.begin(), target_info.end());
        temp.insert(temp.end(), 4, 0);
        const auto proof = hmac_md5(key, concat({server_challenge, temp}));
        const auto nt_response = concat({proof, temp});
        const auto lm_response = concat({hmac_md5(key, concat({server_challenge, client_challenge})), client_challenge});
        const auto base_key = hmac_md5(key, proof);
        Bytes exported = base_key, encrypted_key;
        if (flags & f_key_exch) {
            exported = random_bytes(16);
            encrypted_key = exported;
            Rc4(base_key).apply(encrypted_key);
        }
        const bool unicode = flags & f_unicode;
        auto encode = [&](const std::u16string& value) {
            return unicode ? utf16le(value) : Bytes(value.begin(), value.end());
        };
        auto out = header(3, 72);
        append(out, 12, lm_response);
        append(out, 20, nt_response);
        append(out, 28, encode(ctx.identity.domain));
        append(out, 36, encode(ctx.identity.user));
        append(out, 44, encode(widen(domain_name)));
        append(out, 52, encrypted_key);
        put32(out, 60, flags);
        version(out, 64);
        ctx.session_key = exported;
        ctx.peer_user = ctx.identity.user;
        ctx.peer_domain = ctx.identity.domain;
        derive_keys(ctx);
        return out;
    }

    // ---- server

    Bytes challenge_message(Context& ctx, View negotiate) {
        check(negotiate, 1);
        if (negotiate.size() < 16) throw Dword{invalid_token};
        const auto flags = supported(get32(negotiate, 12)) | f_target_info | f_target_server | f_request_target;
        ctx.flags = flags;
        ctx.negotiate.assign(negotiate.begin(), negotiate.end());
        ctx.server_challenge = random_bytes(8);
        const bool unicode = flags & f_unicode;
        const auto target = unicode ? utf16le(widen(domain_name)) : Bytes(domain_name.begin(), domain_name.end());
        Bytes info;
        auto pair = [&](std::uint16_t id, View value) {
            const auto at = info.size();
            info.resize(at + 4);
            put16(info, at, id);
            put16(info, at + 2, std::uint16_t(value.size()));
            info.insert(info.end(), value.begin(), value.end());
        };
        const auto name = utf16le(widen(domain_name));
        pair(2, name);
        pair(1, name);
        pair(4, utf16le(u"transmute"));
        pair(3, utf16le(u"transmute"));
        const auto now = now_filetime();
        pair(7, View(reinterpret_cast<const std::uint8_t*>(&now), 8));
        pair(0, {});
        auto out = header(2, 56);
        put32(out, 20, flags);
        std::memcpy(out.data() + 24, ctx.server_challenge.data(), 8);
        version(out, 48);
        append(out, 12, target);
        append(out, 40, info);
        ctx.challenge = out;
        return out;
    }

    void verify_authenticate(Context& ctx, View message) {
        check(message, 3);
        if (message.size() < 64) throw Dword{invalid_token};
        const auto flags = get32(message, 60);
        const bool unicode = flags & f_unicode;
        auto decode = [&](View value) { return unicode ? from_utf16le(value) : std::u16string(value.begin(), value.end()); };
        const auto nt_response = field(message, 20);
        const auto domain = decode(field(message, 28)), user = decode(field(message, 36));
        const auto encrypted_key = field(message, 52);
        // The local account database: the interactive user, no password.
        if (fold(user) != fold(widen(user_name)) || nt_response.size() < 16 + 28) throw Dword{logon_denied};
        const auto key = ntowf2(u"", user, domain);
        const View proof = nt_response.first(16), temp = nt_response.subspan(16);
        const auto expected = hmac_md5(key, concat({ctx.server_challenge, temp}));
        if (!std::equal(expected.begin(), expected.end(), proof.begin())) throw Dword{logon_denied};
        const auto base_key = hmac_md5(key, proof);
        ctx.flags = flags;
        ctx.session_key = base_key;
        if ((flags & f_key_exch) && encrypted_key.size() == 16) {
            ctx.session_key.assign(encrypted_key.begin(), encrypted_key.end());
            Rc4(base_key).apply(ctx.session_key);
        }
        ctx.peer_user = user;
        ctx.peer_domain = domain;
        derive_keys(ctx);
    }

    // ---- message protection (3.4.4.2, with extended session security)

    struct Buffers {
        std::vector<Va> data;      // SECBUFFER_DATA pointers and lengths
        std::vector<Dword> sizes;
        std::vector<bool> sealed;  // false for SECBUFFER_READONLY_WITH_CHECKSUM: signed, not encrypted
        Va token{};
        Dword token_size{};
    };
    static Buffers buffers(Call& c, Va desc) {
        auto& m = c.memory;
        Buffers result;
        if (!desc) throw Dword{invalid_token};
        const auto count = m.read<Dword>(desc + 4);
        const auto list = m.read<Va>(desc + 8);
        for (Dword i = 0; i < count; ++i) {
            const auto buffer = list + 16 * Va(i);
            const auto type = m.read<Dword>(buffer + 4);
            if ((type & 0xfff) == 1 && !(type & 0x80000000u)) {
                result.data.push_back(m.read<Va>(buffer + 8));
                result.sizes.push_back(m.read<Dword>(buffer));
                result.sealed.push_back(!(type & 0x10000000u));
            } else if ((type & 0xfff) == 2 && !result.token) {
                result.token = m.read<Va>(buffer + 8);
                result.token_size = m.read<Dword>(buffer);
            }
        }
        return result;
    }
    static Bytes gather(Call& c, const Buffers& list, bool sealed_only = false) {
        Bytes out;
        for (std::size_t i = 0; i < list.data.size(); ++i) {
            if (sealed_only && !list.sealed[i]) continue;
            const auto at = out.size();
            out.resize(at + list.sizes[i]);
            if (list.sizes[i]) c.memory.read(list.data[i], out.data() + at, list.sizes[i]);
        }
        return out;
    }
    static void scatter(Call& c, const Buffers& list, View data) {
        std::size_t at = 0;
        for (std::size_t i = 0; i < list.data.size(); ++i) {
            if (!list.sealed[i]) continue;
            if (list.sizes[i]) c.memory.write(list.data[i], data.data() + at, list.sizes[i]);
            at += list.sizes[i];
        }
    }
    static Bytes signature(View key, Rc4& seal, bool key_exchange, Dword sequence, View message) {
        const auto checksum = hmac_md5(key, concat({View(reinterpret_cast<const std::uint8_t*>(&sequence), 4), message}));
        Bytes out(16);
        put32(out, 0, 1);
        std::memcpy(out.data() + 4, checksum.data(), 8);
        if (key_exchange) seal.apply(std::span(out).subspan(4, 8));
        put32(out, 12, sequence);
        return out;
    }

    Context& established(Va handle_address, Call& c) {
        if (!handle_address) throw Dword{invalid_handle};
        const auto it = contexts.find(c.memory.read<Va>(handle_address));
        if (it == contexts.end()) throw Dword{invalid_handle};
        if (it->second.state != 2) throw Dword{invalid_handle};
        return it->second;
    }

    Va dispatch(Text name, Call& c) {
        auto& m = c.memory;
        auto dword = [&](unsigned i) { return Dword(c.arg(i)); };
        const bool wide = name.back() == 'W';

        if (name.starts_with("EnumerateSecurityPackages")) {
            if (!c.arg(0) || !c.arg(1)) throw Dword{invalid_token};
            std::vector<const Package*> list;
            for (const auto& package : packages) list.push_back(&package);
            m.write<Dword>(c.arg(0), Dword(list.size()));
            m.write<Va>(c.arg(1), package_infos(c, list, wide));
            return sec_ok;
        }
        if (name.starts_with("QuerySecurityPackageInfo")) {
            if (!c.arg(0) || !c.arg(1)) throw Dword{not_found};
            const auto* package = find_package(text(c, c.arg(0), wide));
            if (!package) throw Dword{not_found};
            const std::array<const Package*, 1> list{package};
            m.write<Va>(c.arg(1), package_infos(c, list, wide));
            return sec_ok;
        }
        if (name == "FreeContextBuffer") {
            if (c.arg(0)) vm.release(c.arg(0));
            return sec_ok;
        }
        if (name.starts_with("AcquireCredentialsHandle")) {
            // (principal, package, use, logon id, auth data, get key, argument, handle*, expiry*)
            if (!c.arg(1)) throw Dword{not_found};
            const auto* package = find_package(text(c, c.arg(1), wide));
            if (!package) throw Dword{not_found};
            const auto use = dword(2) & 3;
            if (!use) throw Dword{no_credentials};
            if (!c.arg(7)) throw Dword{invalid_handle};
            Credential credential{package, use, identity(c, c.arg(4))};
            // An inbound credential can only stand for the local account.
            const auto id = handle();
            credentials.emplace(id, std::move(credential));
            m.write<Va>(c.arg(7), id);
            m.write<Va>(c.arg(7) + 8, Va(package->rpc));
            if (c.arg(8)) m.write<std::int64_t>(c.arg(8), INT64_MAX);
            return sec_ok;
        }
        if (name == "FreeCredentialsHandle") {
            if (!c.arg(0) || !credentials.erase(m.read<Va>(c.arg(0)))) throw Dword{invalid_handle};
            return sec_ok;
        }
        if (name.starts_with("QueryCredentialsAttributes")) {
            // (handle, attribute, buffer): SECPKG_CRED_ATTR_NAMES only.
            if (!c.arg(0)) throw Dword{invalid_handle};
            const auto it = credentials.find(m.read<Va>(c.arg(0)));
            if (it == credentials.end()) throw Dword{invalid_handle};
            if (dword(1) != 1) throw Dword{unsupported};
            if (!c.arg(2)) throw Dword{invalid_token};
            const auto full = it->second.identity.domain + u"\\" + it->second.identity.user;
            m.write<Va>(c.arg(2), put_string(c, full, wide));
            return sec_ok;
        }
        if (name.starts_with("InitializeSecurityContext")) {
            // (credential, context, target, requirements, reserved, data representation,
            //  input, reserved, new context, output, attributes*, expiry*)
            const auto requested = dword(3);
            const Va existing = c.arg(1) ? m.read<Va>(c.arg(1)) : 0;
            Context* ctx;
            Va id;
            if (!existing) {
                if (!c.arg(0)) throw Dword{invalid_handle};
                const auto cred = credentials.find(m.read<Va>(c.arg(0)));
                if (cred == credentials.end()) throw Dword{invalid_handle};
                if (!(cred->second.use & 2)) throw Dword{no_credentials};
                if (!c.arg(8)) throw Dword{invalid_handle};
                id = handle();
                Context fresh;
                fresh.package = cred->second.package;
                fresh.identity = cred->second.identity;
                const auto token = negotiate_message(fresh, requested);
                put_token(c, c.arg(9), token, requested & req_allocate);
                fresh.state = 1;
                fresh.attributes = context_attributes(requested, false);
                contexts.emplace(id, std::move(fresh));
                m.write<Va>(c.arg(8), id);
                m.write<Va>(c.arg(8) + 8, Va(cred->second.package->rpc));
                if (c.arg(10)) m.write<Dword>(c.arg(10), context_attributes(requested, false));
                if (c.arg(11)) m.write<std::int64_t>(c.arg(11), INT64_MAX);
                return continue_needed;
            }
            const auto it = contexts.find(existing);
            if (it == contexts.end() || it->second.server) throw Dword{invalid_handle};
            ctx = &it->second;
            id = existing;
            if (ctx->state != 1) throw Dword{internal_error};
            const auto challenge = input_token(c, c.arg(6));
            if (challenge.empty()) throw Dword{invalid_token};
            const auto token = authenticate_message(*ctx, challenge);
            put_token(c, c.arg(9), token, requested & req_allocate);
            ctx->attributes = context_attributes(requested, false);
            if (c.arg(8)) { m.write<Va>(c.arg(8), id); m.write<Va>(c.arg(8) + 8, Va(ctx->package->rpc)); }
            if (c.arg(10)) m.write<Dword>(c.arg(10), ctx->attributes);
            if (c.arg(11)) m.write<std::int64_t>(c.arg(11), INT64_MAX);
            return sec_ok;
        }
        if (name == "AcceptSecurityContext") {
            // (credential, context, input, requirements, data representation,
            //  new context, output, attributes*, expiry*)
            const auto requested = dword(3);
            const auto input = input_token(c, c.arg(2));
            if (input.empty()) throw Dword{invalid_token};
            const Va existing = c.arg(1) ? m.read<Va>(c.arg(1)) : 0;
            if (!existing) {
                if (!c.arg(0)) throw Dword{invalid_handle};
                const auto cred = credentials.find(m.read<Va>(c.arg(0)));
                if (cred == credentials.end()) throw Dword{invalid_handle};
                if (!(cred->second.use & 1)) throw Dword{no_credentials};
                Context fresh;
                fresh.package = cred->second.package;
                fresh.server = true;
                const auto token = challenge_message(fresh, input);
                put_token(c, c.arg(6), token, requested & req_allocate);
                fresh.state = 1;
                const auto id = handle();
                contexts.emplace(id, std::move(fresh));
                if (!c.arg(5)) throw Dword{invalid_handle};
                m.write<Va>(c.arg(5), id);
                m.write<Va>(c.arg(5) + 8, Va(cred->second.package->rpc));
                if (c.arg(7)) m.write<Dword>(c.arg(7), context_attributes(requested, true));
                if (c.arg(8)) m.write<std::int64_t>(c.arg(8), INT64_MAX);
                return continue_needed;
            }
            const auto it = contexts.find(existing);
            if (it == contexts.end() || !it->second.server || it->second.state != 1) throw Dword{invalid_handle};
            verify_authenticate(it->second, input);
            it->second.attributes = context_attributes(requested, true);
            put_token(c, c.arg(6), {}, false);
            if (c.arg(5)) { m.write<Va>(c.arg(5), existing); m.write<Va>(c.arg(5) + 8, Va(it->second.package->rpc)); }
            if (c.arg(7)) m.write<Dword>(c.arg(7), it->second.attributes);
            if (c.arg(8)) m.write<std::int64_t>(c.arg(8), INT64_MAX);
            return sec_ok;
        }
        if (name == "DeleteSecurityContext") {
            if (!c.arg(0) || !contexts.erase(m.read<Va>(c.arg(0)))) throw Dword{invalid_handle};
            return sec_ok;
        }
        if (name == "CompleteAuthToken") {
            if (!c.arg(0) || !contexts.contains(m.read<Va>(c.arg(0)))) throw Dword{invalid_handle};
            return sec_ok;
        }
        if (name == "ApplyControlToken") throw Dword{unsupported};
        if (name == "ImpersonateSecurityContext" || name == "RevertSecurityContext") {
            established(c.arg(0), c);
            return sec_ok;
        }
        if (name == "QuerySecurityContextToken") throw Dword{unsupported};
        if (name.starts_with("QueryContextAttributes")) {
            // (context, attribute, buffer)
            if (!c.arg(0)) throw Dword{invalid_handle};
            const auto it = contexts.find(m.read<Va>(c.arg(0)));
            if (it == contexts.end()) throw Dword{invalid_handle};
            auto& ctx = it->second;
            const auto out = c.arg(2);
            if (!out) throw Dword{invalid_token};
            switch (dword(1)) {
            case 0: // SECPKG_ATTR_SIZES
                m.write<Dword>(out, 2888);
                m.write<Dword>(out + 4, 16);
                m.write<Dword>(out + 8, 0);
                m.write<Dword>(out + 12, 16);
                return sec_ok;
            case 1: { // SECPKG_ATTR_NAMES
                if (ctx.state != 2) throw Dword{invalid_handle};
                const auto full = (ctx.server ? ctx.peer_domain : ctx.identity.domain) + u"\\" +
                                  (ctx.server ? ctx.peer_user : ctx.identity.user);
                m.write<Va>(out, put_string(c, full, wide));
                return sec_ok;
            }
            case 2: // SECPKG_ATTR_LIFESPAN
                m.write<std::int64_t>(out, 0);
                m.write<std::int64_t>(out + 8, INT64_MAX);
                return sec_ok;
            case 5: { // SECPKG_ATTR_KEY_INFO
                if (ctx.state != 2) throw Dword{invalid_handle};
                m.write<Va>(out, put_string(c, u"HMAC-MD5", wide));
                m.write<Va>(out + 8, put_string(c, u"RSADSI RC4", wide));
                m.write<Dword>(out + 16, 128);
                m.write<Dword>(out + 20, 0xffffff76u); // KERB_CHECKSUM_HMAC_MD5
                m.write<Dword>(out + 24, 0x6801);      // CALG_RC4
                return sec_ok;
            }
            case 9: { // SECPKG_ATTR_SESSION_KEY
                if (ctx.state != 2) throw Dword{invalid_handle};
                const auto block = allocate(ctx.session_key.size());
                m.write(block, ctx.session_key.data(), ctx.session_key.size());
                m.write<Dword>(out, Dword(ctx.session_key.size()));
                m.write<Va>(out + 8, block);
                return sec_ok;
            }
            case 10: case 12: { // SECPKG_ATTR_PACKAGE_INFO, SECPKG_ATTR_NEGOTIATION_INFO
                const auto* package = &packages[1]; // the negotiated package is NTLM
                const std::array<const Package*, 1> list{package};
                m.write<Va>(out, package_infos(c, list, wide));
                if (dword(1) == 12) m.write<Dword>(out + 8, ctx.state == 2 ? 0 : 1); // COMPLETE or OPTIMISTIC
                return sec_ok;
            }
            case 14: // SECPKG_ATTR_FLAGS
                m.write<Dword>(out, ctx.attributes);
                return sec_ok;
            default: throw Dword{unsupported};
            }
        }
        if (name == "MakeSignature" || name == "VerifySignature" || name == "EncryptMessage" || name == "DecryptMessage") {
            // (context, qop/flags, SecBufferDesc*, sequence[, qop*])
            auto& ctx = established(c.arg(0), c);
            const bool key_exchange = ctx.flags & f_key_exch;
            const auto desc = c.arg(name == "MakeSignature" || name == "EncryptMessage" ? 2 : 1);
            const auto list = buffers(c, desc);
            if (!list.token) throw Dword{invalid_token};
            // Without SIGN or SEAL the signature is the dummy one: version 1
            // and zeros, with no sequence numbers (MS-NLMP 3.4.2).
            const bool dummy = !(ctx.flags & (f_sign | f_seal));
            if (name == "MakeSignature" || name == "EncryptMessage") {
                if (list.token_size < 16) throw Dword{buffer_too_small};
                if (name == "EncryptMessage" && !(ctx.flags & f_seal)) throw Dword{unsupported};
                const auto data = gather(c, list);
                Bytes sig(16);
                put32(sig, 0, 1);
                if (name == "EncryptMessage") {
                    auto sealed = gather(c, list, true);
                    ctx.seal_out.apply(sealed);
                    sig = signature(ctx.sign_out, ctx.seal_out, key_exchange, ctx.sequence_out++, data);
                    scatter(c, list, sealed);
                } else if (!dummy) {
                    sig = signature(ctx.sign_out, ctx.seal_out, key_exchange, ctx.sequence_out++, data);
                }
                m.write(list.token, sig.data(), sig.size());
                // The token length becomes the signature length.
                const auto count = m.read<Dword>(desc + 4);
                const auto items = m.read<Va>(desc + 8);
                for (Dword i = 0; i < count; ++i)
                    if ((m.read<Dword>(items + 16 * Va(i) + 4) & 0xfff) == 2) { m.write<Dword>(items + 16 * Va(i), 16); break; }
                return sec_ok;
            }
            if (list.token_size < 16) throw Dword{invalid_token};
            Bytes received(16);
            m.read(list.token, received.data(), 16);
            if (dummy && name == "VerifySignature") {
                Bytes expected(16);
                put32(expected, 0, 1);
                if (expected != received) throw Dword{message_altered};
                return sec_ok;
            }
            if (name == "DecryptMessage") {
                if (!(ctx.flags & f_seal)) throw Dword{unsupported};
                auto sealed = gather(c, list, true);
                ctx.seal_in.apply(sealed);
                scatter(c, list, sealed);
            }
            const auto data = gather(c, list);
            const auto sequence = get32(received, 12);
            const auto expected = signature(ctx.sign_in, ctx.seal_in, key_exchange, ctx.sequence_in, data);
            if (sequence != ctx.sequence_in) throw Dword{out_of_sequence};
            ++ctx.sequence_in;
            if (!std::equal(expected.begin(), expected.end(), received.begin())) throw Dword{message_altered};
            return sec_ok; // the quality-of-protection output stays untouched
        }

        // LSA client: an untrusted connection exists; only MSV1_0 and
        // Kerberos are known packages, and nothing answers calls into them.
        if (name == "LsaConnectUntrusted") {
            if (!c.arg(0)) return 0xc000000du;
            m.write<Va>(c.arg(0), 0x1e0001);
            return 0;
        }
        if (name == "LsaDeregisterLogonProcess") return 0;
        if (name == "LsaFreeReturnBuffer") { if (c.arg(0)) vm.release(c.arg(0)); return 0; }
        if (name == "LsaLookupAuthenticationPackage") {
            // (handle, LSA_STRING*, package*)
            if (!c.arg(1) || !c.arg(2)) return 0xc000000du;
            const auto length = m.read<std::uint16_t>(c.arg(1));
            std::string value(length, '\0');
            if (length) m.read(m.read<Va>(c.arg(1) + 8), value.data(), length);
            Dword id;
            if (value == "Negotiate") id = 0;
            else if (value == "MICROSOFT_AUTHENTICATION_PACKAGE_V1_0" || value == "NTLM") id = 1;
            else if (value == "Kerberos") id = 2;
            else return 0xc00000feu; // STATUS_NO_SUCH_PACKAGE
            m.write<Dword>(c.arg(2), id);
            return 0;
        }
        if (name == "LsaCallAuthenticationPackage") {
            // (handle, package, buffer, length, return buffer*, length*, status*).
            // The call reaches the package; its protocol status reports the
            // answer. No logon session has a caller name or Kerberos tickets.
            if (c.arg(4)) m.write<Va>(c.arg(4), 0);
            if (c.arg(5)) m.write<Dword>(c.arg(5), 0);
            if (c.arg(6)) m.write<Dword>(c.arg(6), 0);
            if (dword(1) > 2) return 0xc00000feu; // STATUS_NO_SUCH_PACKAGE
            if (!c.arg(2) || dword(3) < 4) return 0xc000000du;
            const auto message = m.read<Dword>(c.arg(2));
            Dword protocol = 0xc00000bbu; // STATUS_NOT_SUPPORTED
            if (dword(1) == 0 && message == 1) protocol = 0xc000005fu; // NegGetCallerName: no session
            else if (dword(1) == 2 && (message == 1 || message == 14 || message == 20)) {
                // KERB_QUERY_TKT_CACHE_RESPONSE with no tickets.
                const auto block = allocate(8);
                m.write<Dword>(block, message);
                if (c.arg(4)) m.write<Va>(c.arg(4), block);
                if (c.arg(5)) m.write<Dword>(c.arg(5), 8);
                protocol = 0;
            }
            if (c.arg(6)) m.write<Dword>(c.arg(6), protocol);
            return 0;
        }
        if (name == "LsaGetLogonSessionData") {
            // (LUID*, SECURITY_LOGON_SESSION_DATA**): only the account's
            // interactive session exists. The 272-byte record is followed
            // by its strings and SID in the same block.
            if (!c.arg(0) || !c.arg(1)) return 0xc000000du;
            m.write<Va>(c.arg(1), 0);
            if (m.read<Dword>(c.arg(0)) != sids::logon_id || m.read<Dword>(c.arg(0) + 4))
                return 0xc000005fu; // STATUS_NO_SUCH_LOGON_SESSION
            constexpr std::size_t size = 272;
            const std::u16string texts[]{u"Transmute", u"TRANSMUTE", u"NTLM", u"TRANSMUTE"};
            std::size_t total = size + sids::user.size();
            for (const auto& t : texts) total += (t.size() + 1) * 2;
            const auto block = allocate(total);
            m.write<Dword>(block, Dword(size));
            m.write<Dword>(block + 4, sids::logon_id);
            Va at = block + size;
            auto text = [&](std::size_t field, const std::u16string& value) {
                m.write<std::uint16_t>(block + field, std::uint16_t(value.size() * 2));
                m.write<std::uint16_t>(block + field + 2, std::uint16_t(value.size() * 2 + 2));
                m.write(at, value.c_str(), (value.size() + 1) * 2);
                m.write<Va>(block + field + 8, at);
                at += (value.size() + 1) * 2;
            };
            text(16, texts[0]);  // UserName
            text(32, texts[1]);  // LogonDomain
            text(48, texts[2]);  // AuthenticationPackage
            m.write<Dword>(block + 64, 2); // Interactive
            m.write<Dword>(block + 68, 1); // Session
            m.write(at, sids::user.data(), sids::user.size());
            m.write<Va>(block + 72, at);
            m.write<std::uint64_t>(block + 80, logon_time);
            text(88, texts[3]);  // LogonServer
            constexpr std::uint64_t never = 0x7fffffffffffffffull;
            for (std::size_t field : {232, 240, 264}) m.write<std::uint64_t>(block + field, never);
            m.write<Va>(c.arg(1), block);
            return 0;
        }
        throw Dword{unsupported};
    }

    Va put_string(Call& c, const std::u16string& value, bool wide) {
        if (wide) {
            const auto block = allocate((value.size() + 1) * 2);
            c.memory.write(block, value.c_str(), (value.size() + 1) * 2);
            return block;
        }
        const std::string narrow(value.begin(), value.end());
        const auto block = allocate(narrow.size() + 1);
        c.memory.write(block, narrow.c_str(), narrow.size() + 1);
        return block;
    }
};

// The logon session starts with the process, even if its first query is late.
SecurityPackages::SecurityPackages(VirtualMemory& vm) : vm_(vm), logon_time_(now_filetime()) {}
SecurityPackages::~SecurityPackages() = default;

bool SecurityPackages::supports(std::string_view name) {
    static constexpr std::string_view names[]{
        "EnumerateSecurityPackagesA","EnumerateSecurityPackagesW","QuerySecurityPackageInfoA",
        "QuerySecurityPackageInfoW","FreeContextBuffer","AcquireCredentialsHandleA","AcquireCredentialsHandleW",
        "FreeCredentialsHandle","QueryCredentialsAttributesA","QueryCredentialsAttributesW",
        "InitializeSecurityContextA","InitializeSecurityContextW","AcceptSecurityContext","DeleteSecurityContext",
        "CompleteAuthToken","ApplyControlToken","ImpersonateSecurityContext","RevertSecurityContext",
        "QuerySecurityContextToken","QueryContextAttributesA","QueryContextAttributesW","MakeSignature",
        "VerifySignature","EncryptMessage","DecryptMessage","LsaConnectUntrusted","LsaDeregisterLogonProcess",
        "LsaFreeReturnBuffer","LsaLookupAuthenticationPackage","LsaCallAuthenticationPackage",
        "LsaGetLogonSessionData",
    };
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> SecurityPackages::dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (!impl_) impl_ = std::make_unique<Impl>(vm_,logon_time_);
    // SECURITY_STATUS and NTSTATUS results are returned, not set as errors.
    try {
        return impl_->dispatch(name, c);
    } catch (Dword status) {
        return status;
    } catch (const MemoryFault&) {
        return name.starts_with("Lsa") ? 0xc0000005u : invalid_token;
    }
}

} // namespace transmute::win64
