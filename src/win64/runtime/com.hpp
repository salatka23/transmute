#pragma once

#include "win64/memory.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;
class Gui;
class Registry;
class VirtualMemory;

class Com {
public:
    using Modules = std::function<Va(std::string_view,std::span<const Va>)>;
    Com(VirtualMemory& vm, Gui& gui, Registry* registry = nullptr)
        : vm_(vm), gui_(gui), registry_(registry) {}
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va thread, const Modules& modules = {});
    void thread_exit(Va thread, Call* cleanup = nullptr);

private:
    struct Apartment {
        unsigned type{}, depth{}, ole{};
    };
    struct Server {
        Va can_unload{};
        std::uint64_t generation{};
        unsigned calls{};
        bool probing{};
        std::optional<std::chrono::steady_clock::time_point> idle;
    };
    struct Registration {
        std::array<std::uint8_t,16> clsid{};
        Va object{}, owner{};
        unsigned apartment{}, contexts{}, flags{}, borrowers{};
        bool consumed{}, suspended{}, revoked{};
        bool same_apartment(Va thread, unsigned type) const {
            return apartment==1 ? type==1 : thread==owner && type!=1;
        }
    };
    static std::u16string class_key(const std::array<std::uint8_t,16>& clsid);
    Va activate(std::string_view name, Call& call, const Modules& modules, Va thread, std::optional<unsigned> apartment);
    Va registration(std::string_view name, Call& call, Va thread);
    void collect(Call& call, const Modules& modules, unsigned delay_ms);
    VirtualMemory& vm_;
    Gui& gui_;
    Registry* registry_;
    std::mutex mutex_;
    std::map<Va,Apartment> apartments_;
    std::map<Va,Server> servers_; // one loader reference per in-process module
    std::map<unsigned,std::shared_ptr<Registration>> registrations_;
    unsigned next_cookie_{1}, server_references_{};
    std::map<Va,Va> drops_;
    Va sta_{};
};

} // namespace transmute::win64
