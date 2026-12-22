#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;
class Files;

// HKEY handles are local to one guest process. Key/value storage is private
// to the prefix and shared with other processes using that same prefix.
class Registry {
public:
    using Expand = std::function<std::u16string(std::u16string_view)>;
    using Event = std::function<void()>;
    using Events = std::function<Event(Va)>;
    explicit Registry(Files& files, Expand expand = {});
    ~Registry();
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    // Keep the values of a new prefix, some of which are random, from the
    // first process on.
    void prepare();

    // Shell class strings are read only from the prefix. Prefer the
    // per-user overlay unless a caller requested machine-wide classes.
    std::optional<std::u16string> class_string(std::u16string_view key,
        std::u16string_view value, bool user) const;
    // The strings of one key, not expanded, by their folded names. The key is a folded path
    // that starts with the short name of its root, such as hkcu.
    std::map<std::u16string,std::u16string> strings(std::u16string_view key) const;
    static bool owns_handle(Va token);
    // The NT name of an open key, below \REGISTRY. Throws FileError.
    std::u16string key_path(Va handle) const;
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va teb = 0);
    void bind_events(Events events);
    void thread_exit(Va teb);
    void request_stop();

    struct WatchStats {
        std::size_t pending, snapshots;
        bool watching;
    };
    WatchStats watch_stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
