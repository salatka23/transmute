#pragma once

#include "win64/memory.hpp"
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace transmute::win64 {
class Call;
class Files;
class Registry;
class VirtualMemory;
namespace typelib { struct Library; }

class Automation {
public:
    using RegisterService = std::function<Va(std::string_view)>;
    explicit Automation(VirtualMemory& vm);
    ~Automation();
    void bind(const RegisterService& service);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va teb=0);
    void thread_exit(Va teb,Call* cleanup=nullptr);
    // Type libraries read files and the registry once the runtime has them.
    // host_image maps the guest name of an image outside the prefix to its file.
    using HostImage = std::function<std::optional<std::filesystem::path>(std::u16string_view)>;
    void bind_system(Files* files,Registry* registry,HostImage host_image={});
    // CoTaskMemAlloc and CoTaskMemFree for PROPVARIANT payloads.
    using TaskMemory = std::function<Va(std::string_view,Memory&,std::span<const Va>)>;
    void bind_task_memory(TaskMemory task) { task_memory_=std::move(task); }
    // A referenced ITypeInfo for a type of a built-in library.
    Va type_info(Memory& memory,const std::shared_ptr<typelib::Library>& library,std::size_t index);
private:
    TaskMemory task_memory_;
    unsigned prop_clear(Call& call, Va value);
    unsigned prop_copy(Call& call, Va destination, Va source);
    Va prop_api(std::string_view name, Call& call);
    VirtualMemory& vm_;
    struct Arrays;
    struct TypeInfos;
    struct Errors;
    struct TypeLibs;
    Files* files_{};
    Registry* registry_{};
    HostImage host_image_;
    std::shared_ptr<TypeLibs> typelibs_;
    void bind_typelibs(const RegisterService& service);
    static bool typelib_supports(std::string_view name);
    Va typelib_api(std::string_view name,Call& call,Va teb);
    std::shared_ptr<Errors> errors_;
    void bind_errors(const RegisterService& service);
    Va error_api(std::string_view name,Call& call,Va teb);
    Va error_generation(Va teb);
    unsigned dispatch_error(Call& call,Va teb,Va before,unsigned status,Va output);
    std::shared_ptr<TypeInfos> types_;
    std::unique_ptr<Arrays> arrays_;
    Va array_api(std::string_view name, Call& call);
    // Win64 VARIANT, including the second payload word used by records.
    struct Value {
        std::uint16_t type{}, reserved[3]{};
        Va payload{}, extra{};
    };
    static_assert(sizeof(Value)==24 && offsetof(Value,payload)==8);
    static unsigned width(std::uint16_t type);
    static bool valid(std::uint16_t type, bool property = false);
    Va alloc_string(Memory& memory, Va source, Va bytes);
    bool free_string(Memory& memory, Va address);
    unsigned duplicate(Call& call, Value& value);
    unsigned release(Call& call, const Value& value);
    unsigned clear(Call& call, Va out, std::uint16_t element = 12, bool property = false);
    unsigned assign(Call& call, Va out, Value value, std::uint16_t element, bool replace);
    unsigned commit(Call& call, Va out, Value value, std::uint16_t element, bool replace);
    static unsigned dereference(Memory& memory, Value& value);
    unsigned convert(Call& call, Value input, std::uint16_t target, std::uint16_t flags,
                     unsigned locale, Value& result);
    unsigned convert_extended(Call& call, Value input, std::uint16_t target, std::uint16_t flags,
                              unsigned locale, Value& result);
    static bool variant_supports(std::string_view name);
    Va variant_api(std::string_view name, Call& call);
    static bool variant_math_supports(std::string_view name);
    Va variant_math(std::string_view name, Call& call);
    Va dispatch_api(std::string_view name, Call& call);
    Va type_api(std::string_view name, Call& call,Va teb);
    unsigned copy_array(Call& call, Va source, Va& result);
    unsigned destroy_array(Call& call, Va source);
};

} // namespace transmute::win64
