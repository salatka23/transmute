#include "win64/runtime/cert_store.hpp"

#include "win64/abi/call.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <set>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Dword = std::uint32_t;
constexpr Dword not_found = 0x80092004u;   // CRYPT_E_NOT_FOUND
constexpr Dword invalid_handle = 6, invalid_parameter = 87, more_data = 234;
constexpr Va first_store = 0x1a0000, store_limit = 0x1b0000;

} // namespace

struct CertStores::Impl {
    std::mutex mutex;
    std::map<Va,unsigned> stores; // handle -> reference count
    Va next{first_store};

    Va open() {
        std::lock_guard lock(mutex);
        if (stores.size() >= store_limit - first_store) return 0;
        while (stores.contains(next)) next = next + 1 == store_limit ? first_store : next + 1;
        const auto handle = next;
        stores.emplace(handle,1);
        next = next + 1 == store_limit ? first_store : next + 1;
        return handle;
    }

    bool valid(Va handle) {
        std::lock_guard lock(mutex);
        return stores.contains(handle);
    }

    Va dispatch(Name name, Call& c) {
        if (name == "CertOpenStore" || name == "CertOpenSystemStoreW" || name == "CertOpenSystemStoreA") {
            // A provider name or numeric provider; every kind opens empty.
            const auto handle = open();
            if (!handle) c.error(8);
            return handle;
        }
        if (name == "CertDuplicateStore") {
            std::lock_guard lock(mutex);
            const auto it = stores.find(c.arg(0));
            if (it == stores.end()) { c.error(invalid_handle); return 0; }
            ++it->second;
            return c.arg(0);
        }
        if (name == "CertCloseStore") {
            std::lock_guard lock(mutex);
            const auto it = stores.find(c.arg(0));
            if (!c.arg(0)) return 1;
            if (it == stores.end()) { c.error(invalid_handle); return 0; }
            if (!--it->second) stores.erase(it);
            return 1;
        }
        if (name == "CertAddStoreToCollection") {
            if (!valid(c.arg(0)) || !valid(c.arg(1))) { c.error(invalid_handle); return 0; }
            return 1;
        }
        if (name == "CertRemoveStoreFromCollection") return 0;
        if (name == "CertEnumCertificatesInStore" || name == "CertEnumCRLsInStore" ||
            name == "CertFindCertificateInStore" || name == "CertEnumCTLsInStore") {
            const auto store = c.arg(0);
            if (!valid(store)) { c.error(invalid_handle); return 0; }
            c.error(not_found);
            return 0;
        }
        if (name == "CertFreeCertificateContext" || name == "CertFreeCRLContext" || name == "CertFreeCTLContext")
            return 1; // no context is ever handed out
        if (name == "CertGetEnhancedKeyUsage") {
            if (!c.arg(0) || !c.arg(3)) { c.error(invalid_parameter); return 0; }
            c.error(not_found);
            return 0;
        }
        if (name == "CertGetNameStringA" || name == "CertGetNameStringW") {
            // No certificate context exists, so only the empty string fits.
            const auto buffer = c.arg(4);
            const auto size = Dword(c.arg(5));
            if (buffer && size) {
                if (name.back() == 'W') c.memory.write<char16_t>(buffer,0);
                else c.memory.write<char>(buffer,0);
            }
            (void)more_data;
            return 1;
        }
        c.error(invalid_parameter);
        return 0;
    }
};

CertStores::CertStores(VirtualMemory&) : impl_(std::make_unique<Impl>()) {}
CertStores::~CertStores() = default;

bool CertStores::supports(Name name) {
    constexpr Name names[]{"CertOpenStore","CertOpenSystemStoreW","CertOpenSystemStoreA","CertDuplicateStore",
        "CertCloseStore","CertAddStoreToCollection","CertRemoveStoreFromCollection","CertEnumCertificatesInStore",
        "CertEnumCRLsInStore","CertEnumCTLsInStore","CertFindCertificateInStore","CertFreeCertificateContext",
        "CertFreeCRLContext","CertFreeCTLContext","CertGetEnhancedKeyUsage","CertGetNameStringA","CertGetNameStringW"};
    return std::ranges::find(names,name) != std::end(names);
}

std::optional<Va> CertStores::dispatch(Name name, Call& c) {
    if (!supports(name)) return std::nullopt;
    try { return impl_->dispatch(name,c); }
    catch (const MemoryFault&) { c.error(998); return 0; }
}

} // namespace transmute::win64
