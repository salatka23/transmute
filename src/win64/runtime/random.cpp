#include "win64/runtime/random.hpp"
#include "win64/abi/call.hpp"
#include "win64/host/darwin/random.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
#include <vector>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
constexpr Dword bad_flags = 0x80090009u, bad_keyset = 0x80090016u, bad_keyset_parameter = 0x8009001fu;

bool generate(Memory& memory, Va address, Va length) {
    if (!address || length > UINT64_MAX - address) return false;
    const Va end = address + length;
    for (Va p = address; p < end;) {
        if ((memory.rights(p) & (Write | Guard)) != Write) return false;
        p += std::min(end - p, page_size - (p & (page_size - 1)));
    }
    std::array<std::byte,4096> bytes;
    for (Va p = address; p < end;) {
        const auto n = std::min<Va>(bytes.size(), end - p);
        host::random_bytes(std::span(bytes).first(n));
        memory.write(p, bytes.data(), n);
        p += n;
    }
    return true;
}

} // namespace

bool RandomProviders::supports(std::string_view name) {
    return name == "CryptAcquireContextW" || name == "CryptAcquireContextA" ||
           name == "CryptReleaseContext" || name == "CryptGenRandom" || name == "BCryptGenRandom" ||
           name == "ProcessPrng" || name == "CryptContextAddRef" || name == "CryptGetProvParam" ||
           name == "CryptGetUserKey";
}

Va RandomProviders::dispatch(std::string_view name, Call& c) {
    auto fail = [&](Dword code) -> Va { c.error(code); return 0; };
    const bool cng = name == "BCryptGenRandom";
    constexpr Dword invalid_parameter = 0xc000000du;
    try {
        if (name=="ProcessPrng") {
            // SIZE_T is 64 bits here, unlike the DWORD lengths in CryptoAPI.
            if (!c.arg(1)) return 1;
            return generate(c.memory,c.arg(0),c.arg(1)) ? 1 : fail(87);
        }
        if (cng) {
            // The default CNG RNG does not require opening an algorithm provider.
            if (c.arg(0)) return 0xc0000008u;
            const auto flags = Dword(c.arg(3));
            if ((flags & ~1u) != 2u) return invalid_parameter;
            return generate(c.memory,c.arg(1),Dword(c.arg(2))) ? 0 : invalid_parameter;
        }
        std::unique_lock lock(mutex_);
        const auto token = c.arg(0);
        if (name == "CryptAcquireContextW" || name == "CryptAcquireContextA") {
            if (!token) return fail(87);
            const auto type = Dword(c.arg(3)), flags = Dword(c.arg(4));
            if (!type || type > 999) return fail(0x80090014u);
            if (type != 1 && type != 24) return fail(0x80090017u);
            if (c.arg(2)) return fail(bad_keyset_parameter);
            constexpr Dword verify = 0xf0000000u, silent = 0x40;
            if (flags & ~(verify | silent)) return fail(bad_flags);
            if ((flags & verify) != verify) return fail(flags & verify ? bad_flags : bad_keyset);
            if (c.arg(1)) return fail(bad_keyset_parameter);
            if (contexts_.size() == 65536) return fail(8);
            for (;;) {
                const auto handle = next_++;
                if (next_ == 0xa0000) next_ = 0x90000;
                if (!contexts_.emplace(handle, Context{type, 1}).second) continue;
                try { c.memory.write(token,handle); }
                catch (...) { contexts_.erase(handle); throw; }
                return 1;
            }
        }
        if (!contexts_.contains(token)) return fail(6);
        auto& context = contexts_.at(token);
        if (name == "CryptReleaseContext") {
            // A nonzero reserved flag reports NTE_BAD_FLAGS but still releases.
            if (!--context.references) contexts_.erase(token);
            return Dword(c.arg(1)) ? fail(bad_flags) : 1;
        }
        if (name == "CryptContextAddRef") {
            // (provider, reserved, flags)
            if (c.arg(1) || Dword(c.arg(2))) return fail(bad_flags);
            ++context.references;
            return 1;
        }
        if (name == "CryptGetUserKey") return fail(0x8009000du); // NTE_NO_KEY: verify contexts hold no keys
        if (name == "CryptGetProvParam") {
            // (provider, parameter, data, length*, flags)
            if (!c.arg(3)) return fail(87);
            std::vector<std::uint8_t> value;
            auto put_text = [&](std::string_view text) { value.assign(text.begin(), text.end()); value.push_back(0); };
            auto put_dword = [&](Dword v) { value.resize(4); std::memcpy(value.data(), &v, 4); };
            switch (Dword(c.arg(1))) {
            case 3: put_dword(2); break;                    // PP_IMPTYPE: CRYPT_IMPL_SOFTWARE
            case 4: put_text(context.type == 24 ? "Microsoft Enhanced RSA and AES Cryptographic Provider"
                                                : "Microsoft Base Cryptographic Provider v1.0"); break;
            case 5: put_dword(0x200); break;                // PP_VERSION 2.0
            case 6: case 36: put_text(""); break;           // PP_CONTAINER, PP_UNIQUE_CONTAINER
            case 16: put_dword(context.type); break;        // PP_PROVTYPE
            default: return fail(0x8009000au);              // NTE_BAD_TYPE
            }
            const auto available = c.memory.read<Dword>(c.arg(3));
            c.memory.write<Dword>(c.arg(3), Dword(value.size()));
            if (!c.arg(2)) return 1;
            if (available < value.size()) return fail(234);
            c.memory.write(c.arg(2), value.data(), value.size());
            return 1;
        }
        lock.unlock();
        return generate(c.memory,c.arg(2),Dword(c.arg(1))) ? 1 : fail(87);
    } catch (const MemoryFault&) {
        return cng ? invalid_parameter : fail(87);
    } catch (const std::bad_alloc&) {
        return cng ? 0xc0000017u : fail(8);
    }
}

} // namespace transmute::win64
