#pragma once

#include "win64/loader/pe.hpp"

#include <map>
#include <mutex>
#include <set>

namespace transmute::win64 {

class Call;

// Offsets passed to the reader and returned in ResourceEntry are relative
// to the start of the resource directory. Only the on-disk leaf uses an RVA.
using ResourceReader = std::function<std::vector<std::uint8_t>(unsigned offset, unsigned size)>;
struct ResourceEntry {
    std::uint32_t offset{}, size{};
};
std::optional<ResourceEntry> find_resource(PeDirectory directory, const ResourceReader& read,
                                           unsigned type, unsigned name, unsigned language = 0);

class ResourceApi {
public:
    void set_image(Va base, PeDirectory directory, bool main = false);
    void unload(Va base);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Image {
        PeDirectory directory{};
        std::map<Va, ResourceEntry> info;
        std::set<Va> loaded;
    };
    std::mutex mutex_;
    std::map<Va, Image> images_;
    Va main_{};
};

} // namespace transmute::win64
