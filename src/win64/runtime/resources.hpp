#pragma once

#include "win64/loader/pe.hpp"

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <variant>

namespace transmute::win64 {

class Call;
class File;
class PeDataFile;
class VirtualMemory;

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
    Va map_datafile(Memory& memory, VirtualMemory& vm, const PeDataFile& data, std::shared_ptr<File> file);
    bool free_datafile(VirtualMemory& vm, Va handle);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    // EnumResourceTypes/Names/Languages: the keys one level below the
    // given type (and name). Returns a Win32 error code on failure.
    using Listed = std::variant<std::uint32_t, std::u16string>;
    unsigned list(Call& call, Va module, Va type, Va name, unsigned depth, bool wide,
                  std::vector<Listed>& keys);

private:
    struct Image {
        PeDirectory directory{};
        Va root{};
        std::shared_ptr<File> file; // Keeps a resource-only mapping's sharing contract alive.
        std::map<Va, ResourceEntry> info;
        std::set<Va> loaded;
    };
    std::mutex mutex_;
    std::map<Va, Image> images_;
    Va main_{};
};

} // namespace transmute::win64
