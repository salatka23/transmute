#include "win64/runtime/random.hpp"
#include "win64/abi/call.hpp"
#include "win64/host/darwin/random.hpp"

#include <algorithm>
#include <array>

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
           name == "ProcessPrng";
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
                if (!contexts_.insert(handle).second) continue;
                try { c.memory.write(token,handle); }
                catch (...) { contexts_.erase(handle); throw; }
                return 1;
            }
        }
        if (!contexts_.contains(token)) return fail(6);
        if (name == "CryptReleaseContext") {
            // A nonzero reserved flag reports NTE_BAD_FLAGS but still releases.
            contexts_.erase(token);
            return Dword(c.arg(1)) ? fail(bad_flags) : 1;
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
