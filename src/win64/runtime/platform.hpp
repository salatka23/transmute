#pragma once

#include "win64/memory.hpp"

#include <atomic>
#include <mutex>
#include <map>
#include <set>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// Host-independent Windows process views. Affinity is a virtual mask and
// console handlers only apply to events sent to this guest.
class Platform {
public:
    explicit Platform(VirtualMemory& vm);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va teb=0);
    void thread_exit(Va teb);
    // A main image whose manifest requires administrator rights runs as if
    // the user consented to elevation: its guest token is elevated and in
    // BUILTIN\Administrators. No host privilege changes.
    void set_elevated(bool elevated) { elevated_ = elevated; }
    bool token_handle(Va handle) {
        std::lock_guard lock(mutex_);
        return tokens_.contains(handle);
    }
    // SetTokenInformation(TokenDefaultDacl): an ACL that GetTokenInformation
    // then returns for this token.
    void token_dacl(Va handle, std::vector<std::uint8_t> acl) {
        std::lock_guard lock(mutex_);
        default_dacls_[handle] = std::move(acl);
    }
    // Handlers registered with SetConsoleCtrlHandler, most recent first, or
    // nothing when a Ctrl+C is ignored.
    std::optional<std::vector<Va>> console_handlers(unsigned event);
private:
    std::atomic<bool> elevated_{};
    VirtualMemory& vm_;
    Va created_, pointer_cookie_;
    std::atomic<Va> affinity_{0xff};
    std::atomic<unsigned> error_mode_{};
    std::mutex mutex_;
    std::map<Va,unsigned> thread_modes_;
    std::map<Va,unsigned> tokens_;
    std::map<Va,std::vector<std::uint8_t>> default_dacls_; // by token
    std::set<unsigned> impersonating_; // thread ids after ImpersonateSelf
    Va next_token_ = 0x60000;
    std::vector<Va> console_handlers_;
    bool ignore_ctrl_c_{};
    std::optional<std::u16string> restart_args_;
    unsigned restart_flags_{};
};

} // namespace transmute::win64
