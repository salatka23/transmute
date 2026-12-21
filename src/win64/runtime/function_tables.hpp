#pragma once
#include "win64/abi/seh.hpp"

#include <map>
#include <mutex>
#include <string_view>

namespace transmute::win64 {

class Call;

// AMD64 dynamic unwind registration. Only guest addresses are recorded.
// A lookup returns a snapshot, so no registration lock spans guest callbacks.
class FunctionTables {
    struct Table {
        Va token, base, end, entries;
        std::uint32_t count, capacity, last;
    };
    mutable std::mutex mutex_;
    std::map<Va,Table> ranges_;
    Va next_{0xc0000};
public:
    // RtlInstallFunctionTableCallback: the guest callback supplies the
    // RUNTIME_FUNCTION for a control PC in [base, base+length) on demand.
    struct Callback {
        Va identifier, base, length, function, context;
    };
    static bool supports(std::string_view name);
    Va dispatch(std::string_view name, Call& call);
    std::optional<SehModule> lookup(Va pc) const;
    std::optional<Callback> callback_for(Va pc) const;
private:
    std::map<Va,Callback> callbacks_;
};

} // namespace transmute::win64
