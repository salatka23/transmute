#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace transmute::win64 {

class Call;
class Gui;
class VirtualMemory;

// Private to one emulated process. No NSPasteboard or host data is used.
class Clipboard {
public:
    Clipboard(VirtualMemory& vm, Gui& gui) : vm_(vm), gui_(gui) {}
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va thread);

    using Bytes=std::vector<std::uint8_t>;
    // OLE publishes just the list of formats. Guest code runs on its owning
    // apartment only and never under the clipboard mutex.
    struct Offer {
        Va object{},thread{};
        std::function<unsigned(Call&,unsigned,Bytes&)> render;
        std::function<void(Call&)> release;
        std::set<unsigned> busy;
        bool published{},retired{};
    };
    struct Snapshot {
        Va generation{},object{},owner{};
        bool open{};
        std::vector<unsigned> formats;
    };
    Snapshot snapshot();
    unsigned publish(Call&,Va thread,Va expected,std::shared_ptr<Offer> offer,std::vector<unsigned> formats);
    unsigned read(Call&,Va thread,Va generation,unsigned id,Bytes& bytes);
    unsigned flush(Call&,Va thread);
    void detach(Call* cleanup,Va thread);
    bool load_global(Memory&,Va handle,Bytes& bytes);
    Va store_global(Memory&,const Bytes&,unsigned flags=2);
    bool write_global(Memory&,Va handle,const Bytes&);

private:
    std::shared_ptr<Offer> retire();
    unsigned render(Call&,Va thread,unsigned id,std::unique_lock<std::mutex>& lock);
    void add_converted();
    void drop_converted();
    unsigned convert(Call&,Va thread,unsigned id,std::unique_lock<std::mutex>& lock);
    void notify(Memory&);
    VirtualMemory& vm_;
    Gui& gui_;
    std::mutex mutex_;
    std::vector<std::u16string> formats_;
    std::map<std::u16string,unsigned> names_;
    std::vector<std::pair<unsigned,Va>> contents_;
    // Formats the system makes, and the format each one is made from.
    std::map<unsigned,unsigned> converted_;
    std::set<Va> listeners_;
    Va thread_{}, window_{}, owner_{}, viewer_{};
    unsigned serial_{1};
    Va generation_{1};
    std::shared_ptr<Offer> offer_;
    bool dirty_{};
};

} // namespace transmute::win64
