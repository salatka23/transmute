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
class Clipboard;
class Gui;
class Files;
class Registry;
class VirtualMemory;

class Com {
public:
    using Modules = std::function<Va(std::string_view,std::span<const Va>)>;
    using RegisterService = std::function<Va(std::string_view)>;
    Com(VirtualMemory& vm, Gui& gui, Registry* registry = nullptr, Files* files = nullptr)
        : vm_(vm), gui_(gui), registry_(registry), files_(files) {}
    ~Com();
    void bind(const RegisterService& service);
    void bind_clipboard(Clipboard& clipboard) { clipboard_=&clipboard; }
    void bind_drag(const RegisterService& user32) {
        drag_api_={user32("PeekMessageW"),user32("DispatchMessageW"),user32("SetWindowLongPtrW")};
    }
    static bool supports(std::string_view name);
    static bool shell_supports(std::string_view name);
    static bool shlwapi_supports(std::string_view name);
    static bool storage_supports(std::string_view name);
    std::optional<Va> shell(std::string_view name, Call& call);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va thread, const Modules& modules = {});
    void thread_exit(Va thread, Call* cleanup = nullptr);

    // A class other built-in DLLs serve. Added before the first guest instruction.
    using Constructor = std::function<unsigned(Call&,const std::array<std::uint8_t,16>&,Va)>;
    void add_class(const std::array<std::uint8_t,16>& clsid, Constructor creator);
    // The same for a class that can be part of an aggregate. The third
    // argument is the controlling IUnknown, or zero.
    using AggregateConstructor = std::function<unsigned(Call&,const std::array<std::uint8_t,16>&,Va,Va)>;
    void add_aggregate_class(const std::array<std::uint8_t,16>& clsid, AggregateConstructor creator);

private:
    struct Apartment {
        unsigned type{}, depth{}, ole{};
        bool dragging{};
        Va message_filter{};
        std::uint64_t identity{};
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
    std::array<std::uint8_t,16> treated_as(std::array<std::uint8_t,16> id) const; // the class CoTreatAsClass put in its place
    Va activate(std::string_view name, Call& call, const Modules& modules, Va thread, std::optional<unsigned> apartment);
    Va registration(std::string_view name, Call& call, Va thread);
    void collect(Call& call, const Modules& modules, unsigned delay_ms);
    Va allocator(std::string_view name, Call& call);
    Va heap(Memory& memory, std::string_view operation, Va value = 0, Va size = 0);
    Va resize_task(Memory& memory, Va address, Va size);
    Va task_string(Memory& memory, Va output, std::u16string_view value);
    struct NativeStreams;
    void bind_streams(const RegisterService& service);
    Va stream(std::string_view name, Call& call);
    unsigned create_wic_stream(Memory& memory,Va out);
    Va persist(std::string_view name, Call& call);
    struct BuiltinClasses;
    std::shared_ptr<BuiltinClasses> builtins_;
    void bind_classes(const RegisterService& service);
    struct Marshaling;
    std::shared_ptr<Marshaling> marshaling_;
    void bind_marshal(const RegisterService& service);
    Va marshal_call(std::string_view name,Call& call,Va thread);
    void detach_marshal(Call* cleanup,std::uint64_t apartment);
    Va builtin_entry(const std::array<std::uint8_t,16>& clsid) const;
    Va builtin_call(std::string_view name, Call& call);
    struct Wic;
    std::shared_ptr<Wic> wic_;
    void bind_wic(const RegisterService& service);
    Va wic_call(std::string_view name, Call& call);
    struct Shell;
    std::shared_ptr<Shell> shell_;
    void bind_shell(const RegisterService& service);
    struct Storages;
    std::shared_ptr<Storages> storages_;
    void bind_storage(const RegisterService& service);
    Va storage_call(std::string_view name, Call& call);
    struct Binding;
    std::shared_ptr<Binding> binding_;
    void bind_monikers(const RegisterService& service);
    std::optional<Va> binding_call(std::string_view name, Call& call);
    struct Operations;
    std::shared_ptr<Operations> operations_;
    void bind_operations(const RegisterService& service);
    Va operation_call(std::string_view name,Call& call);
    std::optional<std::u16string> item_path(Va item);
    unsigned create_item(Memory& memory,std::u16string path,Va out);
    void drop_item(Memory& memory,Va item);
    unsigned item_attributes(std::u16string_view path);
    struct Dialogs;
    std::shared_ptr<Dialogs> dialogs_;
    void bind_dialogs(const RegisterService& service);
    Va dialog_call(std::string_view name,Call& call);
    struct Transfer;
    std::shared_ptr<Transfer> transfer_;
    Clipboard* clipboard_{};
    void bind_transfer(const RegisterService& service);
    Va clipboard_call(std::string_view name,Call& call,Va thread);
    void detach_clipboard(Call* cleanup,Va thread);
    std::array<Va,3> drag_api_{};
    struct DropTarget {
        Va object{},thread{},hwnd{};
        unsigned users{};
        bool ready{},revoked{};
    };
    struct Drag;
    Va drag_call(std::string_view name,Call& call,Va thread);
    Va drop_files(std::string_view name,Call& call);
    void detach_drag(Call* cleanup,Va thread);
    Va create_instance_{};
    std::shared_ptr<NativeStreams> streams_;
    VirtualMemory& vm_;
    Gui& gui_;
    Registry* registry_;
    Files* files_;
    std::mutex native_mutex_;
    Va task_heap_{};
    std::size_t task_live_{};
    std::array<Va,9> allocator_slots_{};
    // One object context per apartment, returned by CoGetContextToken and
    // CoGetObjectContext. It answers IUnknown and lives for the process.
    std::array<Va,3> context_slots_{};
    std::map<std::uint64_t,Va> contexts_;
    Va allocator_{};
    unsigned allocator_refs_{};
    std::mutex mutex_;
    std::map<Va,Apartment> apartments_;
    std::uint64_t next_apartment_{},mta_{};
    unsigned mta_usage_{}; // CoIncrementMTAUsage cookies that keep the MTA alive
    std::map<Va,Server> servers_; // one loader reference per in-process module
    std::map<unsigned,std::shared_ptr<Registration>> registrations_;
    unsigned next_cookie_{1}, server_references_{};
    std::map<Va,std::shared_ptr<DropTarget>> drops_;
    Va sta_{};
    // CoRegisterInitializeSpy registrations per thread, in order.
    std::map<Va,std::vector<std::pair<std::uint64_t,Va>>> spies_;
    std::uint64_t next_spy_{1};
    bool security_initialized_{};
};

} // namespace transmute::win64
