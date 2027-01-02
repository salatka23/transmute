#include "win64/runtime/runtime.hpp"
#include "win64/runtime/guard_layout.hpp"
#include "win64/runtime/locale.hpp"
#include "win64/runtime/user_formats.hpp"
#include "win64/gui/richedit_com.hpp"
#include "win64/runtime/service_table.hpp"
#include "win64/abi/cxx_eh.hpp"
#include "win64/runtime/text.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/fallback_services.hpp"
#include "win64/runtime/system_tools.hpp"
#include "win64/runtime/thread_pool.hpp"
#include "win64/runtime/nt_io.hpp"
#include "win64/runtime/urls.hpp"
#include "win64/runtime/shell/folders.hpp"

#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sstream>

namespace transmute::win64 {
namespace {

// Windows quoted command lines double the backslashes that precede a
// literal quote or the closing delimiter of a quoted argument.
void append_argument(std::u16string& result, std::u16string_view value) {
    if (!value.empty() && value.find_first_of(u" \t\"") == value.npos) {
        result += value;
        return;
    }
    result += u'"';
    std::size_t count = 0;
    for (auto ch : value) {
        if (ch == u'\\') { ++count; continue; }
        result.append(ch == u'"' ? 2*count+1 : count, u'\\');
        result += ch;
        count = 0;
    }
    result.append(2*count,u'\\');
    result += u'"';
}

} // namespace

Runtime::Runtime(Launch options)
    : options_(std::move(options)), files_(options_.prefix),
      primary_(std::make_unique<GuestThread>(memory_,options_.mode,options_.limit)), main_(*primary_) {
    if (!options_.image.is_absolute()) options_.image = std::filesystem::absolute(options_.image);
    // A Windows installation always has these folders. Programs query the
    // profile and temporary directories before writing configuration.
    if (files_.created_prefix()) create_folders(options_.prefix);
    system_tools::install(options_.prefix);
    if (!options_.cwd.empty()) files_.set_current_directory(utf16(options_.cwd));
    environment();
    // Inherited launch information is available after environment setup.
    prepare_server();
    shared_ = darwin::Shared::open(files_);
    if (shared_) {
        shared_->enter(ProcessApi::current_id(),ProcessApi::parent_id(),image_name_,darwin::inherited_place());
        if (shared_->self() == darwin::Shared::none) shared_.reset();
    }
    if (shared_) {
        threads_.bind_shared(shared_);
        shared_->on_bell([this] { if (shared_->station_wanted()) open_station(); });
        process_.bind_shared(shared_);
        threads_.object_names().bind_foreign([this](const std::u16string& path, bool insensitive) {
            ObjectNames::Found found;
            const auto made = shared_->find(path,insensitive);
            if (!made.share) return found;
            found.type = static_cast<ObjectType>(made.type);
            const auto& item = made.share->object();
            found.path.assign(item.name,item.units);
            found.object = found.type == ObjectType::Job ? process_.wrap_job(made) : threads_.wrap(made);
            return found;
        });
    }
    threads_.bind_ids(ProcessApi::current_id()+1,[this] { return process_.allocate_thread_id(); });
    streams_.bind(file_api_,process_,[this] { return crt_iob(); },
                  [this] { return crt_data("_fmode"); });
    file_api_.bind_names(threads_.object_names());
    file_api_.completion_ports().bind_alerts([this] { return threads_.apc_pending(); });
    process_.bind_names(threads_.object_names());
    process_.bind_files([this](Va token, bool input) { return file_api_.inherited_stream(token,input); });
    process_.bind_events([this](Va handle) { return threads_.io_event(handle); });
    registry_.prepare(); // reads and writes nothing before the first use
    Locale::bind([this] { return registry_.strings(u"hkcu\\"+fold_case(user_formats_key)); });
    registry_.bind_events([this](Va handle) { return threads_.io_event(handle); });
    file_api_.bind_environment([this](std::u16string_view name) { return env_.get(name); });
    file_api_.bind_events([this](Va handle) { return threads_.io_event(handle); },
        [this](Va callback,Va overlap) { return threads_.io_apc(callback,overlap); });
    system_services_.bind_network({
        [this](Va handle) { return threads_.io_event(handle,false); },
        [this](Va handle) {
            const std::array<Va,1> args{handle};
            Call proxy(memory_,args);
            threads_.dispatch("ResetEvent",proxy);
        },
        [this](Va callback, Va overlap) { return threads_.io_apc(callback,overlap); },
        &file_api_.completion_ports(),
        [this](std::string_view name) { return register_service("mswsock.dll",name); },
        [this](Va window, std::uint32_t message, Va wparam, Va lparam) {
            const std::array<Va,4> args{window,message,wparam,lparam};
            Call proxy(memory_,args);
            gui_.dispatch("PostMessageW",proxy);
        },
        {[this] { return threads_.apc_pending(); },[this](Call& call) { threads_.test_alert(call); },
         [this](std::function<void()> wake) { threads_.interrupt_with(std::move(wake)); }}});
    if (options_.network == Network::Private) system_services_.join_network(options_.network_group);
    if (options_.trace_children) process_.trace_children();
    process_.inherit_network(options_.network == Network::Host,[this] { return system_services_.share_network(); });
    process_.inherit_audio(options_.instant_audio);
    process_.inherit_controllers(options_.controllers);
    process_.inherit_d3d(options_.d3d_routes);
    process_.bind_inheritance(ChildInheritance{*this});
    for (auto& [token,handle] : darwin::inherited_handles()) {
        // A handle that this process cannot use fails when it is used.
        try { import_handle(handle,handle.access,handle.flags,token); }
        catch (const FileError&) {} catch (const ThreadFailure&) {}
    }
    if (const auto& startup = darwin::inherited_startup()) {
        streams_.standard(memory_,startup->standard);
        streams_.inherit(memory_,startup->runtime_data);
    }
    vm_.bind_stubs([this](Va page) { open_stubs(page); });
    file_api_.bind_images([this](Va base, Va size) {
        if (size) vm_.register_image(base,size);
        else vm_.unregister_image(base);
    });
    threads_.bind_waits([this](Va handle,std::function<void()> wake) {
        if (FileApi::owns_wait(handle)) return file_api_.wait_source(handle,std::move(wake));
        return process_.wait_source(handle,std::move(wake));
    });
    stats_.events = options_.events.size();
    if (options_.show_window) gui_.show_window(true);
    gui_.bind_files(files_);
    gui_.bind_shell_lists([this](int side) { return CoreOps::shell_image_list(*this,side); });
    gui_.bind_procedures([this](std::string_view library, std::string_view name) {
        return register_service(library,name);
    });
    gui_.bind_threads([this] { return threads_.live_threads().size(); });
    gui_.script(std::move(options_.events));
    richedit::Hooks rich;
    rich.service = [this](std::string_view name) { return register_service("riched20.dll",name); };
    rich.system = [this](Call& c, std::string_view name, std::span<const Va> args) { return nested_service(c,name,args); };
    rich.type_info = [this](Call& c, unsigned type) { return automation().type_info(c.memory,richedit::tom_library(),type); };
    gui_.bind_richedit(std::move(rich));
    d2d_.bind([this](std::string_view name) { return register_service("d2d1.dll",name); });
    gdiplus_.bind([this](std::string_view name) { return register_service("gdiplus.dll",name); });
    dwrite_.bind([this](std::string_view name) { return register_service("dwrite.dll",name); },
        [this](Call& c, std::string_view name, std::span<const Va> args) { return nested_service(c,name,args); });
    uniscribe_.bind([this](Call& c, std::string_view name, std::span<const Va> args) { return nested_service(c,name,args); });
    graphics_.bind_present([this](Va window, unsigned& width, unsigned& height, bool bgra,
                                  std::span<const std::byte> data) {
        return gui_.present_window(window,width,height,bgra,data);
    });
    graphics_.bind_events(
        [this]() -> Va {
            ThreadApi::ObjectRequest req;
            req.type = ObjectType::Event;
            req.manual = true;
            req.count = 1;
            return threads_.create_object(req);
        },
        [this](Va handle) { return threads_.io_event(handle, false); });
    gl_.bind([this](std::string_view name) { return register_service("opengl32.dll",name); });
    graphics_.bind([this](std::string_view library, std::string_view name) { return register_service(library,name); });
    media_.bind([this](std::string_view library, std::string_view name) { return register_service(library,name); });
    media_.bind_input_signal([this](Va event) {
        const std::array<Va,1> args{event};
        Call proxy(memory_,args);
        threads_.dispatch("SetEvent",proxy);
    });
    media_.bind_input_claim([this](bool mouse, Va window) { gui_.claim_input(mouse,window); });
    gui_.observe_input([this](const InputEvent& event) { media_.input(event); });
    vulkan_.bind([this](std::string_view name) { return register_service("vulkan-1.dll",name); });
    d3dcompiler_.bind([this](std::string_view name) { return register_service("d3dcompiler_47.dll",name); });
    vulkan_.bind_present([this](Va window, unsigned& width, unsigned& height, bool bgra,
                                std::span<const std::byte> data) {
        return gui_.present_window(window,width,height,bgra,data);
    });
}

// These are private callback/vtable slots, separate from the named exports
// that resolve() creates one at a time. Bind on first dispatch so a probe,
// an unused import or a thread exiting without COM allocates no slots.
// Nested services and shell entry points use the same initialization.
Automation& Runtime::automation() {
    std::call_once(automation_once_,[this] {
        automation_.bind_system(&files_,&registry_,
            [this](std::u16string_view name) -> std::optional<std::filesystem::path> {
                if (fold_case(name)==fold_case(image_name_)) return options_.image;
                return {};
            });
        automation_.bind_task_memory([this](std::string_view op,Memory& memory,std::span<const Va> args) -> Va {
            Call nested(memory,args);
            return com().dispatch(op,nested,0).value_or(0);
        });
        automation_.bind([this](std::string_view name) { return register_service("oleaut32.dll",name); });
        automation_ready_.store(true,std::memory_order_release);
    });
    return automation_;
}

Com& Runtime::com() {
    std::call_once(com_once_,[this] {
        bind_com();
        com_ready_.store(true,std::memory_order_release);
    });
    return com_;
}

void Runtime::bind_com() {
    com_.bind_clipboard(clipboard_);
    com_.bind_drag([this](std::string_view name) { return register_service("user32.dll",name); });
    com_.bind([this](std::string_view name) { return register_service("ole32.dll",name); });
    for (const auto& id : Graphics::classes())
        com_.add_class(id,[this,id](Call&, const Graphics::ClassId& iid, Va out) { return graphics_.create(id,iid,out); });
    media_.add_classes(com_);
    // Classes made of CoreOps services take the two halves of the IID, the
    // place of the result and, for monikers, the number of the class.
    const auto native_class = [this](std::uint32_t number, bool standard_class, std::string_view library, std::string_view name) {
        std::array<std::uint8_t,16> id{};
        std::memcpy(id.data(),&number,4);
        if (standard_class) {
            constexpr std::array<std::uint8_t,12> standard{0x91,0x8f,0xce,0x11,0x9d,0xe3,0,0xaa,0,0x4b,0xb8,0x51}; // StdFont, StdPicture
            std::copy(standard.begin(),standard.end(),id.begin()+4);
        } else id[8] = 0xc0, id[15] = 0x46;
        const auto service = register_service(library,name);
        com_.add_class(id,[service,number](Call& c, const std::array<std::uint8_t,16>& iid, Va out) {
            std::array<Va,4> args{0,0,out,number};
            std::memcpy(args.data(),iid.data(),16);
            return unsigned(c.callback(service,args));
        });
    };
    native_class(0x0be35203,true,"ole.pictures","new.font");
    native_class(0x0be35204,true,"ole.pictures","new.picture");
    for (const std::uint32_t number : {0x303,0x304,0x305,0x306,0x309,0x31a}) native_class(number,false,"ole.monikers","new");
}

Va Runtime::nested_service(Call& c, std::string_view name, std::span<const Va> args) {
    Call nested(c,args);
    std::optional<Va> result;
    if (Com::supports(name)) result = com().dispatch(name,nested,c.teb());
    if (!result && ResourceApi::supports(name)) result = resources_.dispatch(name,nested);
    if (!result && Clipboard::supports(name)) result = clipboard_.dispatch(name,nested,c.teb());
    if (!result && Gui::supports(name)) result = gui_.dispatch(name,nested);
    if (!result && Automation::supports(name)) result = automation().dispatch(name,nested,c.teb());
    if (!result && ProcessApi::supports(name)) result = process_.dispatch(name,nested);
    if (!result && ThreadApi::supports(name)) result = threads_.dispatch(name,nested);
    if (!result && VirtualMemory::supports(name)) result = vm_.dispatch(name,nested);
    if (!result && FileApi::supports(name)) result = file_api_.dispatch(name,nested);
    if (!result) throw std::runtime_error("unimplemented nested service " + std::string(name));
    return *result;
}

void Runtime::environment() {
    shared_data_ = std::make_unique<SharedUserData>(memory_);
    memory_.map(peb,0x70000,Read|Write);
    auto* const peb_base = direct_span(memory_,peb,0x70000,fast_write);
    auto put_bytes = [&](Va addr, const void* src, std::size_t len) {
        if (peb_base && addr >= peb && addr - peb <= 0x70000 && len <= 0x70000 - (addr - peb))
            std::memcpy(peb_base + (addr - peb),src,len);
        else memory_.write(addr,src,len);
    };
    auto put = [&](Va addr, const auto& value) { put_bytes(addr,&value,sizeof(value)); };
    put(peb+0x20,parameters);
    env_.initialize(parameters,options_.environment);
    put(peb+0x30,VirtualMemory::process_heap);
    // Programs compare the owner of the loader lock with their thread.
    put(peb+0x110,loader_section);
    put(loader_section,std::array<Va,5>{~Va{},0xffffffff,0,0,0});
    put(peb+0xb8,8u); // as GetSystemInfo reports
    put(peb+0x2c0,1u); // SessionId, as ProcessIdToSessionId reports it
    put(peb+0x118,10u);
    put(peb+0x124,2u); // OSPlatformId: VER_PLATFORM_WIN32_NT
    put(peb+0xc0,std::int64_t{-30ll*24*3600*10000000}); // CriticalSectionTimeout: 30 days
    // Default heap segment reserve and commit, and decommit thresholds.
    put(peb+0xc8,std::array<Va,4>{0x100000,0x2000,0x10000,0x1000});
    put(peb+0x120,std::uint16_t{19045});
    // External tools get a synthetic drive-root name. Programs installed
    // inside the prefix retain their full guest path, independent of cwd.
    const auto root = options_.prefix.is_absolute() ? options_.prefix.lexically_normal()
        : std::filesystem::absolute(options_.prefix).lexically_normal();
    const auto relative = options_.image.lexically_normal().lexically_relative(root);
    const bool inside = !relative.empty() && *relative.begin() != ".." && relative != ".";
    image_name_ = inside ? files_.absolute(u"C:\\" + utf16(relative.generic_string()))
                         : u"C:\\" + utf16(options_.image.filename().string());
    library_paths_.initialize(image_name_,options_.image);
    std::u16string command;
    if (!options_.command_line.empty()) command = utf16(options_.command_line);
    else {
        auto capacity = image_name_.size()+2;
        for (const auto& value : options_.arguments) capacity += 3+value.size();
        command.reserve(std::min<std::size_t>(capacity,32767));
        append_argument(command,image_name_);
        for (const auto& value : options_.arguments) {
            command += u' ';
            append_argument(command,utf16(value));
        }
    }
    if (command.size() >= 32767 || image_name_.size() > 32767)
        throw std::runtime_error("Windows command line too long");
    auto unicode = [&](Va descriptor, Va storage, const std::u16string& text) {
        put(descriptor,static_cast<std::uint16_t>(2*text.size()));
        put(descriptor+2,static_cast<std::uint16_t>(2*text.size()+2));
        put(descriptor+8,storage);
        put_bytes(storage,text.c_str(),2*(text.size()+1));
    };
    command_w_ = process_strings;
    command_a_ = process_strings+0x10000;
    unicode(parameters+0x70,command_w_,command);
    unicode(parameters+0x60,process_strings+0x30000,image_name_);
    const auto ansi = utf8(command);
    put_bytes(command_a_,ansi.c_str(),ansi.size()+1);
    // _pgmptr's narrow image path; the wide one is the PEB's ImagePathName.
    const auto image_ansi = utf8(image_name_);
    put_bytes(process_strings+0x20000,image_ansi.c_str(),image_ansi.size()+1);
    // The window fields of STARTUPINFO, and its strings in both widths.
    // Keep the inherited descriptor block in place. A top-level launch
    // already has both encodings of its default window title above.
    const auto& inherited = darwin::inherited_startup();
    darwin::StartupFields defaults;
    if (!inherited) {
        defaults.values[7] = 0x100;
        defaults.desktop = u"WinSta0\\Default";
    }
    const auto& startup = inherited ? *inherited : defaults;
    put(parameters+0x20,startup.standard);
    put(parameters+0x88,startup.values);
    constexpr std::array<Va,2> narrow{peb+0x50000,peb+0x6a000};
    unicode(parameters+0xb0,peb+0x40000,inherited ? startup.title : image_name_);
    if (inherited) {
        auto title = utf8(startup.title);
        if (title.size() > 0x17fff) title.resize(0x17fff);
        put_bytes(narrow[0],title.c_str(),title.size()+1);
    } else put_bytes(narrow[0],image_ansi.c_str(),image_ansi.size()+1);
    std::u16string truncated;
    const auto& desktop = startup.desktop.size() <= 0xfff ? startup.desktop
        : truncated.assign(startup.desktop,0,0xfff);
    unicode(parameters+0xc0,peb+0x68000,desktop);
    const auto desktop_ansi = utf8(desktop);
    put_bytes(narrow[1],desktop_ansi.c_str(),desktop_ansi.size()+1);
    if (const auto size = startup.runtime_data.size()) {
        const auto data = vm_.allocate(size,true);
        if (!data) throw std::runtime_error("startup data allocation failed");
        memory_.write(data,startup.runtime_data.data(),size);
        put(parameters+0xe0,std::array<std::uint16_t,2>{std::uint16_t(size),std::uint16_t(size)});
        put(parameters+0xe8,data);
    }
    process_.bind_parameters(parameters,narrow);
}

void Runtime::setup_thread(GuestThread& t, unsigned id) {
    // A public thread ID is unique across descendants. Only a local
    // stack slot participates in virtual address and CPU placement.
    const auto slot = ++next_stack_slot_;
    constexpr Va stride = 0x10000000;
    Va allocation = 0x50000000000ull + slot * stride;
    if (memory_.guard_window_enabled() && slot <= (guard_layout::end - guard_layout::stacks) / stride) {
        const auto candidate = guard_layout::stacks + (slot - 1) * stride;
        const auto region = memory_.region(candidate);
        if (!region.allocation_base && region.end >= candidate + stride) allocation = candidate;
    }
    const Va size = 4 << 20;
    // Keep the guarded stack extent 16 KiB-aligned so the top guest stack page
    // shares its Apple Silicon host page with mapped peers instead of faulting.
    const Va map_size = size + (memory_.guard_window_enabled() ? 4 * page_size : page_size);
    const Va top = allocation + map_size;
    const Va teb = allocation + 0xff00000;
    // The stack is committed eagerly. Leave at least two x64 pages below
    // the one-shot guard so a guest filter can run after real exhaustion.
    t.stack={allocation,top,allocation+2*page_size};
    memory_.map(allocation,map_size,Read|Write);
    memory_.protect(t.stack.guard,page_size,Read|Write|Guard);
    memory_.map(teb,0x20000,Read|Write);
    t.cpu.gs_base = teb;
    // Keep virtual CPU identity stable across host scheduling and callbacks.
    // The guest topology exposes one group with eight logical processors.
    t.cpu.tsc_aux = threads_.virtual_processor((slot-1)&7);
    t.cpu.gpr[Rsp] = top;
    t.cpu.rflags = 0x202;
    t.cpu.x87.control = 0x27f; // the x64 ABI starts programs with 53-bit precision
    auto* const teb_base = direct_span(memory_,teb,0x20000,fast_write);
    auto put_teb = [&](Va offset, const auto& value) {
        if (teb_base) std::memcpy(teb_base + offset,&value,sizeof(value));
        else memory_.write(teb + offset,value);
    };
    const Va pid = ProcessApi::current_id();
    put_teb(8,top);
    put_teb(0x10,t.stack.guard+page_size);
    put_teb(0x1478,allocation);
    put_teb(0x30,teb);
    put_teb(0x40,pid);
    put_teb(0x48,Va{id});
    put_teb(0x7d8,std::array<Va,2>{pid,Va{id}}); // RealClientId
    put_teb(0x125a,static_cast<std::uint16_t>(2*261)); // StaticUnicodeString over StaticUnicodeBuffer
    put_teb(0x1260,teb+0x1268);
    put_teb(0x58,teb+0x3000);
    put_teb(0x60,peb);
    put_teb(0x1780,teb+0x12000);
    {
        std::lock_guard lock(tls_mutex_);
        tebs_.push_back(teb);
    }
    t.exception = [this](GuestThread& thread, unsigned code, Va address, std::span<const Va> info) {
        if (code==0x80000001 && info.size()==2 && !thread.stack.exhausted &&
            info[1]-thread.stack.guard<page_size) {
            // Memory consumed this stack's guard. An unrelated PAGE_GUARD
            // allocation keeps STATUS_GUARD_PAGE_VIOLATION.
            thread.stack.exhausted=true;
            memory_.write(thread.cpu.gs_base+16,thread.stack.bottom);
            code=0xc00000fd; // STATUS_STACK_OVERFLOW
        } else if (code==0x80000001 && info.size()==2) {
            // A stack the program made and named in the TEB grows as on
            // Windows: the guard page below the limit moves down.
            const auto teb = thread.cpu.gs_base, guard = info[1] & ~Va{page_size-1};
            if (guard+page_size==memory_.read<Va>(teb+16) && guard>memory_.read<Va>(teb+0x1478)+page_size) {
                const std::array<Va,4> next{guard-page_size,page_size,0x1000,0x104}; // MEM_COMMIT, guarded
                Call commit(memory_,next);
                if (vm_.dispatch("VirtualAlloc",commit).value_or(0)) {
                    memory_.write(teb+16,guard);
                    return true;
                }
            }
        }
        return raise(thread,SehException{code,0,address,{info.begin(),info.end()}});
    };
    t.service = [this](GuestThread& thread) { dispatch(thread); };
    t.code_at = [this](Va address) {
        const auto page = (address-service_base)/page_size;
        return page < stubs_.size() && stubs_[page].load(std::memory_order_acquire) == Stub::Open;
    };
    t.patched = &stubs_open_;
    if (!options_.trace) {
        t.engine.bind_services([this,&t](Cpu& cpu, Va pc) {
            return &cpu == &t.cpu && chain_service(t,pc);
        });
    }
}

Va Runtime::thread_block(unsigned id) {
    std::lock_guard lock(tls_mutex_);
    for (const auto teb : tebs_) if (memory_.read<Va>(teb+0x48) == id) return teb;
    return 0;
}

// The folders every Windows installation and user profile has.
void Runtime::create_folders(const std::filesystem::path& prefix) {
    std::error_code error;
    for (const char* folder : {"Users/Transmute/AppData/Roaming","Users/Transmute/AppData/Local",
                               "Users/Transmute/Documents","Users/Transmute/Desktop","Users/Public",
                               "ProgramData","Program Files","Temp","Windows/System32"})
        std::filesystem::create_directories(prefix / folder,error);
    // The shell's legacy CSIDL folders exist in every profile, so
    // SHGetSpecialFolderPath succeeds without CSIDL_FLAG_CREATE.
    for (const auto& location : shell_folders::locations) {
        if (location.csidl>0xff || !location.path) continue;
        auto path=location.resolve(shell_folders::current_user);
        if (!path.starts_with(u"C:\\")) continue;
        std::ranges::replace(path,u'\\',u'/');
        std::filesystem::create_directories(prefix / utf8(path.substr(3)),error);
    }
}

void Runtime::request_stop() {
    stopping_ = true;
    once_.request_stop();
    process_.request_stop();
    system_services_.request_stop();
    file_api_.request_stop();
    registry_.request_stop();
    threads_.request_stop();
}

void Runtime::exit_process(GuestThread& t, unsigned code, bool force) {
    t.exited=true;
    GuestThread* expected=nullptr;
    if (!exit_owner_.compare_exchange_strong(expected,&t)) return;
    t.exit_code=code;
    forced_exit_=force;
    // Wake a main thread blocked in a native service as well as running
    // guest code. The calling worker must never try to join itself.
    request_stop();
}

Runtime::~Runtime() {
    if (shared_) shared_->silence();
    parent_server_.reset();
}

void Runtime::leave(std::uint32_t code) noexcept {
    if (shared_) shared_->silence();
    parent_server_.reset();
    if (shared_) shared_->leave(code);
}

void Runtime::prepare_process_exit() noexcept {
    // All workers, callbacks and reports are finished. The main engine
    // contains only process-private code and translation bookkeeping.
    // Leave those allocations to _exit, but still destroy files, IPC,
    // cache keys and shared views in normal member order.
    primary_.release();
    if (cache_) cache_->prepare_process_exit();
    vm_.prepare_process_exit();
    memory_.prepare_process_exit();
}

std::uint32_t Runtime::run() try {
    auto stop_workers = [&] {
        const Profiler::Span ending(profiler.teardown);
        main_.stop = nullptr;
        request_stop();
        threads_.join_all();
    };
    Va value;
    try {
        // TLS initializers and DLL entry points can start workers before
        // main. Join them on all error paths before reporting CPU state.
        // A worker INT 29h also stops a main thread executing pure guest code.
        main_.stop = &stopping_;
        const auto primary = ProcessApi::current_id()+1;
        setup_thread(main_,primary);
        threads_.attach(main_);
        const auto context = await_parent();
        if (options_.cache) {
            if (options_.mode != Mode::Jit) throw std::runtime_error("--cache requires --engine jit");
            const Profiler::Span reading(profiler.cache_load);
            cache_ = std::make_unique<PersistentCache>(files_,options_.prefix);
            stats_.cache_rejected = cache_->rejected();
            main_.engine.attach(cache_->new_view());
        }
        Va base;
        {
            const Profiler::Span loading(profiler.load);
            load(main_,"ntdll.dll",true);
            base = load(main_,options_.image.filename().string(),true,true);
        }
        auto& exe = modules_.at(base);
        const Profiler::Span running(profiler.run);
        // A CLI-only PE32+ may have no native bootstrap. Enter the same
        // service through the ABI so nested P/Invoke sees a valid guest stack.
        const auto entry = exe.image->entry_rva();
        // A parent may have moved the first thread before it started.
        const auto* first = context ? service_index_.find(context->rip) : nullptr;
        if (context && !(first && first->name == "RtlUserThreadStart")) {
            auto start = main_.cpu;
            const auto teb = start.gs_base;
            const auto processor = start.tsc_aux;
            start = *context;
            start.gs_base = teb;
            start.tsc_aux = processor;
            value = main_.enter(start);
        } else if (context) value = main_.call(context->gpr[Rcx],std::array<Va,1>{context->gpr[Rdx]},false);
        else value = entry ? main_.call(base+entry,options_.entry_args,false)
                      : main_.call(register_service("mscoree.dll","_CorExeMain"),{},false);
        if (main_.exited && !stopping_) {
            // An explicit thread exit does not terminate other threads.
            const auto code = main_.exit_code;
            leave_thread(main_,primary,code);
            if (!stopping_) {
                const auto& stack = main_.stack;
                release_thread(primary,main_.cpu.gs_base,stack.bottom,stack.top-stack.bottom);
                threads_.retire_primary(code);
                if (shared_) shared_->primary_ended(code);
                report_primary_exit(code);
                threads_.wait_for_stop();
            }
        }
    } catch (...) {
        stop_workers();
        throw;
    }
    stop_workers();
    auto& caller = exiting_worker_ ? exiting_worker_->thread : main_;
    const bool explicit_exit = caller.exited;
    const auto code = explicit_exit ? caller.exit_code : static_cast<std::uint32_t>(value);
    if (!forced_exit_) {
        const Profiler::Span ending(profiler.teardown);
        const auto saved = caller.cpu;
        caller.exited = false;
        caller.stop = nullptr;
        destroy_fls(caller);
        const auto order = order_;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            if (auto found = modules_.find(*it); found != modules_.end() && found->second.initialized)
                notify(caller,found->second,0,true);
        }
        // exit() already flushed CRT streams via crt_exit(). _exit(), _Exit()
        // and ExitProcess() leave buffered CRT streams unflushed, while a
        // direct return from entry() still flushes buffered output.
        if (!explicit_exit) streams_.flush_all();
        caller.cpu = saved;
    }
    if (exiting_worker_) release_worker(*exiting_worker_);
    if (options_.wait_children) stats_.children = process_.finish_children();
    if (cache_) {
        const Profiler::Span writing(profiler.cache_save);
        cache_->save();
        stats_.cache_rejected = cache_->rejected(); // now with the records that were looked up
    }
    if (gui_.pending_script()) throw std::runtime_error(std::to_string(gui_.pending_script()) +
        " unconsumed event script messages, guest exit " + std::to_string(code));
    return code;
} catch (const crt::Aborted&) {
    return 3;
} catch (const GuestFastFail& failure) {
    // All workers have joined. Do not enter guest destructors or DLL detach.
    ++stats_.exceptions;
    std::fprintf(stderr,"transmute-win64: noncontinuable fast-fail 0x%08x at guest RIP 0x%llx (RCX=0x%llx)\n",
                 GuestFastFail::code,static_cast<unsigned long long>(failure.address),
                 static_cast<unsigned long long>(failure.reason));
    return GuestFastFail::code;
}

bool Runtime::supports(std::string_view name) {
    static constexpr std::array<std::string_view,63> known{
        "AddVectoredExceptionHandler","DebugBreak","ExitProcess","ExitThread",
        "FlsAlloc","FlsFree","FlsGetValue","FlsSetValue",
        "FreeLibrary","FreeLibraryAndExitThread",
        "GetCommandLineA","GetCommandLineW","GetCurrentProcess","GetCurrentProcessId",
        "GetCurrentProcessorNumber","GetCurrentProcessorNumberEx",
        "GetCurrentThread","GetCurrentThreadId","GetCurrentThreadStackLimits",
        "GetLastError","GetModuleFileNameA","GetModuleFileNameW",
        "GetModuleHandleA","GetModuleHandleExA","GetModuleHandleExW","GetModuleHandleW",
        "GetProcAddress","ImageNtHeader","IsThreadAFiber",
        "LoadLibraryA","LoadLibraryExA","LoadLibraryExW","LoadLibraryW",
        "NtReadFile","NtWriteFile","RaiseException","ReadFile","ReadFileEx",
        "RemoveVectoredExceptionHandler","RtlAddVectoredExceptionHandler","RtlCaptureContext",
        "RtlImageNtHeader","RtlLookupFunctionEntry","RtlLookupFunctionTable","RtlPcToFileHeader",
        "RtlRaiseException","RtlRemoveVectoredExceptionHandler","RtlRestoreContext",
        "RtlUnwind","RtlUnwindEx","RtlVirtualUnwind",
        "SetLastError","SetThreadStackGuarantee","SetUnhandledExceptionFilter",
        "TlsAlloc","TlsFree","TlsGetValue","TlsSetValue",
        "UnhandledExceptionFilter","WriteFile","WriteFileEx",
        "__C_specific_handler","__C_specific_handler_noexcept"
    };
    static_assert(std::ranges::is_sorted(known));
    // Check O(1) / high-frequency Win32/CRT tables before heavy GUI/COM/Graphics scans.
    return std::binary_search(known.begin(),known.end(),name) ||
        FileApi::supports(name) || VirtualMemory::supports(name) || ProcessApi::supports(name) ||
        ThreadApi::supports(name) || Streams::supports(name) || Environment::supports(name) ||
        Platform::supports(name) || Registry::supports(name) || Text::supports(name) ||
        InitOnce::supports(name) || FunctionTables::supports(name) || LibraryPaths::supports(name) ||
        Toolhelp::supports(name) || psapi_supports(name) || ResourceApi::supports(name) ||
        VersionApi::supports(name) || SystemServices::supports(name) ||
        name == "MsgWaitForMultipleObjects" || name == "MsgWaitForMultipleObjectsEx" ||
        Com::supports(name) || Clipboard::supports(name) || Urls::supports(name) ||
        Automation::supports(name) || Direct2D::supports(name) || GdiPlus::supports(name) ||
        DirectWrite::supports(name) || Uniscribe::supports(name) || Graphics::supports(name) ||
        !Gl::owner(name).empty() || shell_supports(name) || Gui::supports(name);
}

std::optional<Va> Runtime::system_api(std::string_view name, Call& c, GuestThread& t) {
    if (name=="NtReadFile" || name=="NtWriteFile" || name=="ReadFileEx" || name=="WriteFileEx")
        return native_io(name,c,process_,file_api_,threads_);
    if (name == "TerminateProcess" && c.arg(0)==~Va{0}) {
        exit_process(t,static_cast<unsigned>(c.arg(1)),true);
        return 0;
    }
    if (name == "TerminateJobObject") {
        const auto result = process_.dispatch(name,c);
        if (process_.ended_by_job()) exit_process(t,static_cast<unsigned>(c.arg(1)),true);
        return result;
    }
    if (name == "ExitProcess" || name == "exit" || name == "_exit" || name == "_Exit") {
        const auto code=static_cast<unsigned>(c.arg(0));
        if (name == "exit") crt_exit(t);
        if (!t.exited) exit_process(t,code,false);
        return 0;
    }
    if (name == "SetLastError") {
        c.error(static_cast<unsigned>(c.arg(0)));
        return 0;
    }
    if (name == "GetLastError") return c.error();
    if (name == "GetCurrentProcess") return ~Va{0};
    if (name == "GetCurrentThread") return ~Va{1};
    if (name == "GetCurrentProcessId") return ProcessApi::current_id();
    if (name == "GetCurrentProcessorNumber" || name == "GetCurrentProcessorNumberEx")
        t.cpu.tsc_aux = threads_.virtual_processor(t.cpu.tsc_aux);
    if (name == "GetCurrentProcessorNumber") return t.cpu.tsc_aux;
    if (name == "GetCurrentProcessorNumberEx") {
        // PROCESSOR_NUMBER has a 16-bit group, 8-bit number and reserved byte.
        memory_.write<unsigned>(c.arg(0),t.cpu.tsc_aux<<16);
        return 0;
    }
    if (name == "GetCurrentThreadId") return c.thread_id();
    if (name=="IsThreadAFiber") return is_fiber(t.cpu.gs_base) ? 1 : 0;
    if (name=="GetCurrentThreadStackLimits") {
        memory_.write(c.arg(0),t.stack.bottom);
        memory_.write(c.arg(1),t.stack.top);
        return 0;
    }
    if (name=="SetThreadStackGuarantee" || name=="_resetstkoflw") {
        auto& stack=t.stack;
        const bool reset=name=="_resetstkoflw";
        const auto output=reset ? 0 : c.arg(0);
        const auto prior=stack.guarantee;
        Va requested=prior;
        if (!reset) {
            if (!output) { c.error(87); return 0; }
            requested=memory_.read<unsigned>(output);
            memory_.check_write(output,sizeof(unsigned));
            if (requested<=prior) {
                memory_.write(output,prior);
                return 1;
            }
        }
        const Va reserve=std::max<Va>(2*page_size,(requested+page_size-1)&~(page_size-1));
        const auto guard=stack.bottom+reserve;
        // Leave the active stack, its return address and home slots intact.
        // An impossible request must not weaken the existing protection.
        if (guard+page_size>t.cpu.gpr[Rsp] || guard+page_size>=stack.top ||
            (!reset && stack.exhausted)) {
            // The current guarantee is reported even when the request fails.
            if (!reset) {
                memory_.write(output,prior);
                c.error(87);
            }
            return 0;
        }
        memory_.protect(guard,page_size,Read|Write|Guard);
        if (!stack.exhausted && stack.guard!=guard) memory_.protect(stack.guard,page_size,Read|Write);
        stack.guard=guard;
        stack.exhausted=false;
        memory_.write(t.cpu.gs_base+16,guard+page_size);
        if (!reset) {
            stack.guarantee=static_cast<unsigned>(reserve);
            memory_.write(t.cpu.gs_base+0x1748,stack.guarantee);
            memory_.write(output,prior);
        }
        return 1;
    }
    if (name == "GetCommandLineW") return command_w_;
    if (name == "GetCommandLineA") return command_a_;
    return once_.dispatch(name,c,t.cpu.gs_base);
}

// Most startup slots are never called. Keep route classification off the
// registration path, including for services reached only by hot handlers.
// Concurrent first calls can compute the same mask and CoreOps pointer.
Runtime::Routes Runtime::RegisteredService::routes(std::string_view library, std::string_view name,
                                                   bool is_narrow_alias) const {
    const auto bits = route_bits.load(std::memory_order_acquire);
    if (bits != unknown) return {bits};
    const void* entry = nullptr;
    auto result = find_routes(library,name,&entry);
    if (is_narrow_alias) result.bits |= std::uint64_t{1} << unsigned(Route::NarrowAlias);
    if (entry) core_entry.store(entry,std::memory_order_relaxed);
    route_bits.store(result.bits,std::memory_order_release);
    return result;
}

Runtime::Routes Runtime::find_routes(std::string_view library, std::string_view name, const void** core_out) {
    Routes routes;
    const auto add = [&](Route route, bool serves) { routes.bits |= std::uint64_t(serves) << unsigned(route); };
    add(Route::Fibers,fiber_export(library,name));
    add(Route::Compat,compat_export(library,name));
    add(Route::Profile,profile_export(library,name));
    add(Route::Security,security_export(library,name));
    add(Route::WinRt,winrt_export(library,name));
    add(Route::NtStrings,nt_string_export(library,name));
    add(Route::KernelCore,kernel_core_export(library,name));
    add(Route::ShlwapiText,shlwapi_text_export(library,name));
    add(Route::KernelExtra,kernel_extra_export(library,name));
    add(Route::Loader,loader_export(library,name));
    add(Route::NtThreads,nt_thread_export(library,name));
    add(Route::ShellExec,shell_exec_export(library,name));
    add(Route::Gl,library == Gl::owner(name));
    add(Route::Devices,Devices::owns(library));
    add(Route::HostSocket,HostSockets::handle_service(name));
    add(Route::System,SystemServices::supports(name));
    add(Route::ProcessStatus,psapi_supports(name));
    add(Route::Environment,Environment::supports(name));
    add(Route::Resources,ResourceApi::supports(name));
    add(Route::Version,VersionApi::supports(name));
    add(Route::Com,(Com::supports(name) || (library=="ole32.dll" && name.starts_with("COM."))));
    add(Route::Clipboard,Clipboard::supports(name));
    add(Route::Gui,Gui::supports(name));
    add(Route::Drawing,library=="gdi32.dll" && routes.has(Route::Gui));
    add(Route::Automation,(Automation::supports(name) || (library=="oleaut32.dll" && name.starts_with("AUTO."))));
    add(Route::Text,Text::supports(name));
    add(Route::Toolhelp,(Toolhelp::supports(name) || name=="DuplicateHandle" || name=="SetHandleInformation" || name=="GetHandleInformation"));
    add(Route::Platform,Platform::supports(name));
    add(Route::Process,ProcessApi::supports(name));
    add(Route::Threads,ThreadApi::supports(name));
    add(Route::Registry,Registry::supports(name));
    add(Route::Memory,VirtualMemory::supports(name));
    add(Route::StreamFiles,FileApi::stream_service(name));
    add(Route::Files,FileApi::supports(name));
    add(Route::SystemExtra,system_extra_export(library,name));
    add(Route::Apps,app_export(library,name));
    add(Route::CrtExtra,crt_extra_export(library,name));
    const auto* core = CoreOps::find(library,name);
    if (core_out) *core_out = core;
    add(Route::Core,core != nullptr);
    add(Route::LibraryPaths,LibraryPaths::supports(name));
    add(Route::Streams,Streams::supports(name));
    add(Route::Media,library=="media" || Media::exported(library,name)); // see media/
    static constexpr std::array<std::string_view,24> system_api_names{
        "ExitProcess","GetCommandLineA","GetCommandLineW","GetCurrentProcess","GetCurrentProcessId",
        "GetCurrentProcessorNumber","GetCurrentProcessorNumberEx","GetCurrentThread","GetCurrentThreadId",
        "GetCurrentThreadStackLimits","GetLastError","IsThreadAFiber","NtReadFile","NtWriteFile",
        "ReadFileEx","SetLastError","SetThreadStackGuarantee","TerminateJobObject","TerminateProcess",
        "WriteFileEx","_Exit","_exit","_resetstkoflw","exit"
    };
    static constexpr std::array<std::string_view,17> library_api_names{
        "DisableThreadLibraryCalls","FreeLibrary","FreeLibraryAndExitThread","GetModuleFileNameA",
        "GetModuleFileNameW","GetModuleHandleA","GetModuleHandleExA","GetModuleHandleExW","GetModuleHandleW",
        "GetProcAddress","ImageNtHeader","LoadLibraryA","LoadLibraryExA","LoadLibraryExW","LoadLibraryW",
        "RtlImageNtHeader","RtlPcToFileHeader"
    };
    static constexpr std::array<std::string_view,13> exception_api_names{
        "AddVectoredExceptionHandler","RemoveVectoredExceptionHandler","RtlAddVectoredExceptionHandler",
        "RtlCaptureContext","RtlLookupFunctionEntry","RtlLookupFunctionTable",
        "RtlRemoveVectoredExceptionHandler","RtlVirtualUnwind","SetUnhandledExceptionFilter",
        "UnhandledExceptionFilter","__intrinsic_setjmp","_setjmp","_setjmpex"
    };
    static_assert(std::ranges::is_sorted(system_api_names));
    static_assert(std::ranges::is_sorted(library_api_names));
    static_assert(std::ranges::is_sorted(exception_api_names));
    add(Route::SystemApi,InitOnce::supports(name) || std::binary_search(system_api_names.begin(),system_api_names.end(),name));
    add(Route::LibraryApi,std::binary_search(library_api_names.begin(),library_api_names.end(),name));
    add(Route::ExceptionApi,FunctionTables::supports(name) || std::binary_search(exception_api_names.begin(),exception_api_names.end(),name));
    add(Route::CrtApi,library=="msvcrt.dll" || library=="ucrtbase.dll" || library=="msvcr120.dll" ||
                      library.starts_with("vcruntime140") || library=="msvcp140.dll" || library=="ntdll.dll" ||
                      name=="lstrlenA" || name=="lstrlenW");
    add(Route::TlsApi,name=="ExitThread" || name=="_endthreadex" || name.starts_with("Tls") || name.starts_with("Fls"));
    add(Route::ShellApi,shell_supports(name));
    add(Route::CxxSupport,name.starts_with("cxx.") || cxx_support_export(library,name));
    return routes;
}

// _iob has a single process-lifetime allocation. Keep initialization
// serialized in crt_data, but avoid the CRT lock on every FILE lookup.
Va Runtime::crt_iob() {
    if (const auto base = iob_base_.load(std::memory_order_acquire)) return base;
    const auto base = crt_data("_iob");
    iob_base_.store(base,std::memory_order_release);
    return base;
}

bool Runtime::chain_service(GuestThread& t, Va pc) {
    // Mirror run_until_return's service boundary, including the poll after
    // a potentially blocking call. A patched thunk is guest code instead.
    const auto interrupted = [&] {
        return t.exited || (t.stop && t.stop->load(std::memory_order_relaxed)) ||
            (t.attention && t.attention->load(std::memory_order_acquire));
    };
    if (interrupted() || t.exception_depth || t.exception_origin) return false;
    // Callback returns are not services. Only the exact live ABI bridge may
    // start another invocation, with the chain's remaining instruction budget.
    if (pc == return_pc) return continue_callback(t);
    if (pc > return_pc || (t.patched->load(std::memory_order_acquire) && t.code_at(pc))) return false;
    const auto* found = service_index_.find(pc);
    if (!found || found->hot.chain == HotService::Chain::Never) return false;
    const auto chain = found->hot.chain;
    if (chain == HotService::Chain::Disk || chain == HotService::Chain::File) {
        const auto handle = t.argument(0);
        // ProcessApi also owns anonymous pipes and duplicated standard
        // streams. Keep sockets, named pipes and other handle tables out.
        const bool process_io = (handle >= 0x100 && handle <= 0x102) ||
                                (handle >= 0x40000 && handle < NamedPipes::first);
        if (!HotService::disk_handle(handle) &&
            (chain != HotService::Chain::File || !process_io)) return false;
    }
    if (chain == HotService::Chain::Poll) {
        // The alertable argument is in a register and cannot change before
        // dispatch. Match each wrapper's width, including NT's BOOLEAN.
        // A non-alertable wait may block, but cannot run a guest APC.
        if (found->name == "NtWaitForSingleObject") {
            if (t.argument(1) & 0xff) return false;
        } else if (t.argument(found->name == "SleepEx" ? 1 : 2)) return false;
    }
    const bool routed = chain == HotService::Chain::Routed || chain == HotService::Chain::Poll;
    if ((routed || found->hot.ordinary) && vulkan_.frames_waiting()) return false;
    if (t.abandoned_bridge()) return false;
    ++t.service_count;
    if (routed) dispatch(t,found);
    else if (!dispatch_hot(t,*found)) {
        if (chain != HotService::Chain::LeafOrRouted || vulkan_.frames_waiting()) {
            --t.service_count; // no effect, let the outer loop count the slot
            return false;
        }
        dispatch(t,found);
    }
    if (interrupted()) return false;
    // A comparator may tail-call a leaf such as strcmp. In that case the
    // service popped the callback token and no guest RET reaches the hub.
    if (t.cpu.rip == return_pc && !t.exception_depth && !t.exception_origin)
        return continue_callback(t);
    return true;
}

bool Runtime::dispatch_hot(GuestThread& t, const RegisteredService& service) {
    const auto& hot = service.hot;
    if (hot.handler && hot.handler(*this,t)) return true;
    if (!hot.scalar && !hot.ordinary) return false;
    Call call(t);
    call.msvcrt = service.library == "msvcrt.dll";
    call.legacy_crt = call.msvcrt || service.library == "msvcr120.dll";
    const auto result = hot.scalar ? std::optional<Va>{hot.scalar(call,t,streams_)}
                                   : hot.ordinary(*this,call,service.name);
    if (!result) return false;
    if (!t.exited) t.complete(*result);
    return true;
}

void Runtime::dispatch(GuestThread& t, const RegisteredService* found) {
    const bool in_chain = found != nullptr;
    if (!found) found = service_index_.find(t.cpu.rip);
    if (!found) throw MemoryFault(t.cpu.rip,Execute);
    // Message pumps and file calls are also presentation points.
    if (!in_chain) {
        if (found->hot.ordinary && vulkan_.frames_waiting() && pthread_main_np()) vulkan_.flush_frames();
        if (dispatch_hot(t,*found)) return;
    }
    std::string_view library = found->library;
    std::string_view name = found->name;
    std::optional<CoreOps::TimedResult> timed; // of GetOverlappedResultEx
    if (options_.trace) std::fprintf(stderr, "[%llx] %.*s!%.*s (%llx, %llx, %llx, %llx) ret=%llx\n",
        static_cast<unsigned long long>(t.cpu.gs_base >> 20),
        int(library.size()),library.data(),int(name.size()),name.data(),
        t.argument(0),t.argument(1),t.argument(2),t.argument(3),
        memory_.read<Va>(t.cpu.gpr[Rsp]));
    if (found->unavailable)
        throw std::runtime_error("unimplemented Win64 service " + found->library + "!" + found->name);
    // __chkstk(RAX = frame size) must preserve every register. Guest stacks
    // are committed eagerly, so there are no pages to probe.
    if (!in_chain && name == "__chkstk") {
        t.complete(t.cpu.gpr[Rax]);
        return;
    }
    const auto cached_bits = found->route_bits.load(std::memory_order_acquire);
    const bool check_alias = !name.empty() && name.back() == 'A' &&
        (cached_bits == RegisteredService::unknown || ((cached_bits >> unsigned(Route::NarrowAlias)) & 1));
    std::optional<Service> rewritten;
    std::optional<ScratchMapping> narrow_arguments;
    bool is_narrow_alias = false;
    if (check_alias) {
        rewritten.emplace(*found);
        narrow_arguments.emplace(narrow_alias(t, *rewritten));
        is_narrow_alias = rewritten->name != found->name;
        if (is_narrow_alias) {
            library = rewritten->library;
            name = rewritten->name;
        }
    }
    const char first_ch = name.empty() ? '\0' : name[0];
    // Winsock event objects are kernel events with the same wait results.
    if (first_ch == 'W' && name.size() >= 11 && name[1] == 'S') {
        if (name == "WSACreateEvent") {
            t.cpu.gpr[Rcx] = 0; t.cpu.gpr[Rdx] = 1; t.cpu.gpr[R8] = 0; t.cpu.gpr[R9] = 0;
            name = "CreateEventW";
        } else if (name == "WSACloseEvent") name = "CloseHandle";
        else if (name == "WSASetEvent") name = "SetEvent";
        else if (name == "WSAResetEvent") name = "ResetEvent";
        else if (name == "WSAWaitForMultipleEvents") name = "WaitForMultipleObjectsEx";
    } else if (first_ch == 'D' && library == "ddrawex.dll" && name == "DllGetClassObject") {
        library = "ole32.dll";
        name = "COM.Factory.Get";
    } else if (first_ch == 'G' && name.size() == 21 && name == "GetOverlappedResultEx") {
        // (handle, overlapped, bytes, milliseconds, alertable). Any nonzero
        // timeout waits for completion; zero polls like bWait = FALSE.
        Call request(t);
        timed = CoreOps::await_event(*this,request,t);
        if (t.exited) return;
        if (timed->refused) {
            t.complete(*timed->refused);
            return;
        }
        t.cpu.gpr[R9] = timed->milliseconds != 0;
        name = "GetOverlappedResult";
    }
    // NtWaitForSingleObject(handle, alertable, timeout) shares the Win32 wait
    // implementation. Volatile argument registers carry the translated call.
    const bool nt_wait = first_ch == 'N' && name.size() == 21 && name == "NtWaitForSingleObject";
    if (nt_wait) {
        const auto timeout = t.argument(2);
        Va milliseconds = 0xffffffff;
        if (timeout) {
            const auto value = memory_.read<std::int64_t>(timeout);
            std::int64_t ticks = value;
            if (value > 0) {
                const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count() * 10 + 116444736000000000ll;
                ticks = now - value; // absolute FILETIME becomes a (negative) delay
                if (ticks > 0) ticks = 0;
            }
            const auto delay = -ticks;
            milliseconds = delay <= 0 ? 0 : std::min<std::int64_t>((delay + 9999) / 10000, 0xfffffffe);
        }
        const auto alertable = t.argument(1) & 0xff;
        t.cpu.gpr[Rdx] = milliseconds;
        t.cpu.gpr[R8] = alertable;
        name = "WaitForSingleObjectEx";
    }
    // CoWaitForMultipleHandles(flags, timeout, count, handles, index) is the
    // Win32 wait with an HRESULT and an index out-parameter. The stack slot
    // of the fifth argument becomes WaitForMultipleObjectsEx's bAlertable.
    Va co_wait_index = 0;
    const bool co_wait = !in_chain && first_ch == 'C' && name.size() == 24 && name == "CoWaitForMultipleHandles";
    if (co_wait) {
        constexpr Va wait_all = 1, alertable = 2;
        const auto flags = t.argument(0), timeout = t.argument(1) & 0xffffffff;
        const auto count = t.argument(2) & 0xffffffff, handles = t.argument(3);
        co_wait_index = t.argument(4);
        if (!handles || !count || count > 64 || !co_wait_index || (flags & ~Va{0xf})) {
            t.complete(0x80070057u); // E_INVALIDARG
            return;
        }
        t.cpu.gpr[Rcx] = count;
        t.cpu.gpr[Rdx] = handles;
        t.cpu.gpr[R8] = flags & wait_all ? 1 : 0;
        t.cpu.gpr[R9] = timeout;
        memory_.write<Va>(t.cpu.gpr[Rsp] + 0x28,flags & alertable ? 1 : 0);
        name = "WaitForMultipleObjectsEx";
    }
    if (!in_chain && !library.empty() && library[0] == 'm' && library == "mscoree.dll") {
        if (name == "_CorDllMain") {
            // A pure IL DLL without a managed startup token needs no user
            // entry callback. Its initializers run on first managed access.
            std::lock_guard lock(modules_mutex_);
            const auto module = modules_.find(t.argument(0));
            t.complete(module != modules_.end() && t.argument(1) <= 3 && il_library(module->second));
            return;
        }
        if (name == "_CorExeMain") {
            const auto result = run_managed(t);
            if (!t.exited) t.complete(result);
            return;
        }
    }
    // All rewrites above select a fixed target for this original slot.
    const auto routes = cached_bits != RegisteredService::unknown
        ? Routes{cached_bits}
        : found->routes(library,name,is_narrow_alias);
    // Vulkan frames presented by worker threads reach their windows the
    // next time the GUI thread enters the runtime, e.g. in its message loop.
    if (!in_chain && vulkan_.frames_waiting() && pthread_main_np()) vulkan_.flush_frames();
    Call call(t);
    call.msvcrt = library == "msvcrt.dll";
    call.legacy_crt = call.msvcrt || library == "msvcr120.dll";
    if (!in_chain && !library.empty() && library[0] == 'v' && library == "vulkan-1.dll") {
        const auto result = vulkan_.dispatch(name,call);
        if (!result) throw std::runtime_error("unimplemented Win64 service vulkan-1.dll!" + std::string(name));
        if (options_.trace) std::fprintf(stderr, "[%llx]   -> %.*s = %llx\n",
            static_cast<unsigned long long>(t.cpu.gs_base >> 20), int(name.size()), name.data(),
            static_cast<unsigned long long>(*result));
        if (!t.exited) t.complete(*result);
        return;
    }
    if (routes.has(Route::Media)) {
        const auto result = media_.dispatch(library,name,call);
        if (options_.trace) std::fprintf(stderr, "[%llx]   -> %.*s = %llx\n",
            static_cast<unsigned long long>(t.cpu.gs_base >> 20), int(name.size()), name.data(),
            static_cast<unsigned long long>(result.value_or(0)));
        if (!t.exited) t.complete(result.value_or(0));
        return;
    }
    // Drawing calls are frequent, and no stage before the GUI claims them.
    if (routes.has(Route::Drawing)) {
        const auto result = gui_.dispatch(name,call,true);
        if (options_.trace && result) std::fprintf(stderr, "[%llx]   -> %.*s = %llx (error %u)\n",
            static_cast<unsigned long long>(t.cpu.gs_base >> 20), int(name.size()), name.data(),
            static_cast<unsigned long long>(*result), memory_.read<unsigned>(t.cpu.gs_base + 0x68));
        if (result) { if (!t.exited) t.complete(*result); return; }
    }
    // Kernel handle services addressed to a host socket.
    if (routes.has(Route::HostSocket) && system_services_.owns_socket(call.arg(0))) {
        const auto result = system_services_.socket_handle(name,call);
        if (!t.exited) t.complete(result.value_or(0));
        return;
    }
    if ((name.size() == 7 || name.size() == 11) &&
        (name == "NtClose" || name == "ZwClose" || name == "CloseHandle")) {
        const auto token=call.arg(0);
        const bool nt=name!="CloseHandle";
        // An NT call uses the same object tables and close side effects,
        // but cannot change the last-error value in the guest TEB.
        const std::array<Va,1> args{token};
        Call proxy(memory_,args);
        auto& request=nt ? proxy : call;
        auto closed=platform_.dispatch("CloseHandle",request,t.cpu.gs_base);
        if (!closed) closed=toolhelp_.dispatch("CloseHandle",request);
        if (!closed) closed=process_.dispatch("CloseHandle",request);
        if (!closed) closed=threads_.dispatch("CloseHandle",request);
        if (!closed) closed=file_api_.dispatch("CloseHandle",request);
        if (!closed && nt && Registry::owns_handle(token))
            closed=registry_.dispatch("RegCloseKey",request,t.cpu.gs_base).value()==0;
        if (!closed) request.error(6);
        if (!nt) t.complete(closed.value_or(0));
        else if (closed.value_or(0)) t.complete(0);
        else t.complete(proxy.native_status() ? proxy.native_status() : 0xc0000008u);
        return;
    }
    if (!in_chain && (first_ch == 'R' || first_ch == 'l' || first_ch == '_' || first_ch == 'D')) {
        if (name == "RtlUnwind" || name == "RtlUnwindEx" || name == "RtlRestoreContext" || name == "longjmp")
            transfer_context(name,call,t);
        if (name=="__CxxFrameHandler3" || name=="__CxxFrameHandler" || name=="__CxxFrameHandler4") {
            t.complete(cxx::frame_handler(t,call,seh_callbacks(t),name=="__CxxFrameHandler4"));
            return;
        }
        if (name == "RaiseException.return") {
            t.complete(t.cpu.gpr[Rax]); // a plain RET
            return;
        }
        if (name == "RaiseException" || name == "RtlRaiseException" || name=="_CxxThrowException" ||
            name == "DebugBreak") {
            SehException record;
            if (name == "DebugBreak") record.code = 0x80000003u; // EXCEPTION_BREAKPOINT
            else if (name=="_CxxThrowException") {
                if (!call.arg(0) && !call.arg(1) && !t.active_catch) {
                    signals_.dispatch("terminate",call,t,streams_);
                    return;
                }
                record=cxx::make_exception(t,call,seh_callbacks(t));
                cxx_note_throw(t);
            }
            else if (name == "RtlRaiseException") record = read_exception_record(memory_,call.arg(0));
            else {
                record.code = static_cast<unsigned>(call.arg(0));
                record.flags = static_cast<unsigned>(call.arg(1)) & 1;
                const auto count = std::min(static_cast<unsigned>(call.arg(2)),15u);
                if (count && call.arg(3)) {
                    record.arguments.resize(count);
                    memory_.read(call.arg(3),record.arguments.data(),count * 8);
                }
            }
            if (name == "RaiseException") {
                // RaiseException raises from inside its own (KernelBase) body:
                // ExceptionAddress and the context RIP are not in the caller.
                // Runtimes rely on this to tell a software raise from a fault in
                // their own code. Continuing returns through the stub below.
                auto stub = raise_return_.load();
                if (!stub) {
                    stub = register_service("kernelbase.dll","RaiseException.return");
                    raise_return_.store(stub);
                }
                t.cpu.rip = stub;
                record.address = stub;
            } else {
                t.complete(0); // continuation is the caller's post-call PC and RSP
            }
            if (!record.address) record.address = t.cpu.rip;
            if (!raise(t,record)) {
                if (name=="_CxxThrowException") {
                    signals_.dispatch("terminate",call,t,streams_);
                    return;
                }
                std::ostringstream error;
                error << "unhandled exception 0x" << std::hex << record.code;
                throw std::runtime_error(error.str());
            }
            return;
        }
    }
    if (routes.has(Route::Core)) {
        const auto* entry = static_cast<const CoreOps::Entry*>(found->core_entry.load(std::memory_order_relaxed));
        if (entry ? CoreOps::dispatch_entry(*this,library,name,*entry,call,t)
                  : CoreOps::dispatch(*this,library,name,call,t))
            return;
    }
    std::optional<Va> result;
    if (!library.empty() && library[0] == 'm' && library == "msvcp140.dll") {
        if (StlSync::supports(name))
            result = stl_sync_.dispatch(name,call,threads_,memory_.read<unsigned>(t.cpu.gs_base+0x48));
        else if (msvcp_api(name,call,t)) return; // completes or raises itself
    }
    constexpr auto bit = [](Route r) constexpr { return std::uint64_t{1} << unsigned(r); };
    constexpr std::uint64_t early_routes =
        bit(Route::Fibers) | bit(Route::Compat) | bit(Route::Profile) | bit(Route::Security) |
        bit(Route::WinRt) | bit(Route::NtStrings) | bit(Route::KernelCore) | bit(Route::ShlwapiText) |
        bit(Route::KernelExtra) | bit(Route::Loader) | bit(Route::NtThreads) | bit(Route::SystemExtra) |
        bit(Route::Apps) | bit(Route::ShellExec) | bit(Route::Gl) | bit(Route::Devices);
    if (!result && (routes.bits & early_routes)) {
        if (routes.has(Route::Fibers)) result = fiber_api(name,call,t);
        if (!result && routes.has(Route::Compat)) result = compat_api(name,call,t);
        if (!result && routes.has(Route::Profile)) result = profile_api(name,call);
        if (!result && routes.has(Route::Security)) result = security_api(name,call);
        if (!result && routes.has(Route::WinRt)) result = winrt_api(name,call,t);
        if (!result && routes.has(Route::NtStrings)) result = nt_string_api(name,call);
        if (!result && routes.has(Route::KernelCore)) result = kernel_core_api(name,call,t);
        if (!result && routes.has(Route::ShlwapiText)) result = shlwapi_text_api(name,call);
        if (!result && routes.has(Route::KernelExtra)) result = kernel_extra_api(name,call,t);
        if (!result && routes.has(Route::Loader)) result = loader_api(name,call,t);
        if (!result && routes.has(Route::NtThreads)) result = nt_thread_api(name,call,t);
        if (!result && routes.has(Route::SystemExtra)) result = system_extra_api(library,name,call,t);
        if (!result && routes.has(Route::Apps)) result = app_api(library,name,call,t);
        if (!result && routes.has(Route::ShellExec)) result = shell_exec_api(name,call,t);
        if (!result && routes.has(Route::Gl)) result = gl_.dispatch(name,call,t.cpu.gs_base);
        if (!result && routes.has(Route::Devices)) result = devices_.dispatch(library,name,call);
    }
    if (!result && first_ch == 'N' && name == "NtQueryInformationProcess" && call.arg(0) != ~Va{0}) {
        // A child or another handle to this process (served below as -1).
        result = process_.query_process(call);
        if (!result) t.cpu.gpr[Rcx] = ~Va{0};
    }
    constexpr std::uint64_t mid_routes =
        bit(Route::System) | bit(Route::SystemApi) | bit(Route::LibraryApi) | bit(Route::ExceptionApi) |
        bit(Route::ProcessStatus) | bit(Route::LibraryPaths) | bit(Route::Streams) | bit(Route::CrtApi) |
        bit(Route::TlsApi) | bit(Route::ShellApi) | bit(Route::Environment) | bit(Route::Resources) |
        bit(Route::Version);
    if (!result && (routes.bits & mid_routes)) {
        if (routes.has(Route::System)) result = system_services_.dispatch(library,name,call,t.cpu.gs_base);
        if (!result && routes.has(Route::SystemApi)) result = system_api(name,call,t);
        if (!result && routes.has(Route::LibraryApi)) result = library_api(name,call,t);
        if (!result && routes.has(Route::ExceptionApi)) result = exception_api(name,call,t);
        if (!result && routes.has(Route::ProcessStatus)) result = process_status(name,call);
        if (!result && routes.has(Route::LibraryPaths)) result = library_paths_.dispatch(name,call);
        if (!result && routes.has(Route::Streams)) result = streams_.dispatch(name,call,t.cpu.gs_base);
        if (!result && routes.has(Route::CrtApi)) result = crt_api(name,call,t,library);
        if (!result && routes.has(Route::TlsApi)) result = tls_api(name,call,t);
        if (!result && routes.has(Route::ShellApi)) result = shell_api(name,call);
        if (!result && routes.has(Route::Environment)) result = env_.dispatch(name,call);
        if (!result && routes.has(Route::Resources)) result = resources_.dispatch(name,call);
        if (!result && routes.has(Route::Version)) result = version_.dispatch(name,call);
    }
    if (!result && !library.empty() && (library[0] == 'w' || library[0] == 'd' || library[0] == 'g' || library[0] == 'u')) {
        if (library=="wininet.dll" || library=="winhttp.dll")
            result = Urls::dispatch(name,call);
        else if (library=="d2d1.dll") result = d2d_.dispatch(name,call);
        else if (library=="gdiplus.dll") result = gdiplus_.dispatch(name,call);
        else if (library=="dwrite.dll") result = dwrite_.dispatch(name,call);
        else if (library=="usp10.dll") result = uniscribe_.dispatch(name,call);
        else if (library=="d3dcompiler_47.dll") result = d3dcompiler_.dispatch(name,call);
        else if (library=="d3d11.dll" || library=="d3d12.dll" || library=="dxgi.dll" || library=="d3d9.dll" ||
                 library=="d3d10.dll" || library=="d3d10_1.dll" ||
                 library=="d3d8.dll" || library=="ddraw.dll")
            result = graphics_.dispatch(name,call);
    }
    constexpr std::uint64_t ui_routes =
        bit(Route::Com) | bit(Route::Clipboard) | bit(Route::Gui) | bit(Route::Automation) |
        bit(Route::Text) | bit(Route::Toolhelp);
    if (!result && ((routes.bits & ui_routes) || first_ch == 'M')) {
        if (routes.has(Route::Com)) {
            result = com().dispatch(name,call,t.cpu.gs_base,[&](std::string_view op, std::span<const Va> args) -> Va {
                Call nested(memory_,args);
                return library_api(op,nested,t).value_or(0);
            });
        }
        if (!result && routes.has(Route::Clipboard)) result = clipboard_.dispatch(name,call,t.cpu.gs_base);
        if (!result && first_ch == 'M' && (name=="MsgWaitForMultipleObjects" || name=="MsgWaitForMultipleObjectsEx")) {
            // Kernel handles are polled through the ordinary wait on this guest
            // thread, so mutex ownership and the last error stay per thread.
            const bool ex = name.ends_with("Ex");
            const Va count = t.argument(0), handles = t.argument(1);
            const unsigned flags = ex ? unsigned(t.argument(4)) : (t.argument(2) ? 1u : 0u); // MWMO_WAITALL
            const unsigned timeout = unsigned(ex ? t.argument(2) : t.argument(3));
            const unsigned mask = unsigned(ex ? t.argument(3) : t.argument(4));
            const std::array<Va,4> saved{t.cpu.gpr[Rcx],t.cpu.gpr[Rdx],t.cpu.gpr[R8],t.cpu.gpr[R9]};
            auto poll = [&](unsigned milliseconds) -> Va {
                t.cpu.gpr[Rcx] = count;
                t.cpu.gpr[Rdx] = handles;
                t.cpu.gpr[R8] = flags & 1;
                t.cpu.gpr[R9] = milliseconds;
                Call wait(t);
                const auto status = threads_.dispatch("WaitForMultipleObjects",wait).value_or(0xffffffff);
                t.cpu.gpr[Rcx] = saved[0]; t.cpu.gpr[Rdx] = saved[1]; t.cpu.gpr[R8] = saved[2]; t.cpu.gpr[R9] = saved[3];
                return status;
            };
            if (count > 63 || (count && !handles)) { call.error(87); result = 0xffffffff; }
            else result = gui_.wait_for_input(call, unsigned(count), mask, flags, timeout,
                                              count ? std::function<Va(unsigned)>(poll) : std::function<Va(unsigned)>());
        }
        if (!result && routes.has(Route::Gui)) result = gui_.dispatch(name,call,true);
        if (!result && routes.has(Route::Automation))
            result = automation().dispatch(name,call,t.cpu.gs_base);
        if (!result && routes.has(Route::Text)) result = Text::dispatch(name,call);
        if (!result && routes.has(Route::Toolhelp))
            result = toolhelp_api(name,call);
    }
    constexpr std::uint64_t os_routes =
        bit(Route::Platform) | bit(Route::Process) | bit(Route::Threads) | bit(Route::Registry) |
        bit(Route::Memory) | bit(Route::StreamFiles) | bit(Route::Files);
    if (!result && (routes.bits & os_routes)) {
        if (routes.has(Route::Platform)) {
            // Platform samples this runner only. ProcessApi validates real
            // handles and declines only a handle to this process.
            if (name == "GetProcessTimes" && call.arg(0) != ~Va{}) {
                result = process_.dispatch(name,call);
                if (!result) t.cpu.gpr[Rcx] = ~Va{};
            }
            if (!result) result = platform_.dispatch(name,call,t.cpu.gs_base);
        }
        if (!result && routes.has(Route::Process)) result = process_.dispatch(name,call);
        if (!result && routes.has(Route::Threads)) {
            result = threads_.dispatch(name,call);
            if (name.starts_with("SetThread") || name.starts_with("WaitFor"))
                t.cpu.tsc_aux = threads_.virtual_processor(t.cpu.tsc_aux);
        }
        if (!result && routes.has(Route::Registry)) result = registry_.dispatch(name,call,t.cpu.gs_base);
        if (!result && routes.has(Route::Memory)) {
            std::optional<CoreOps::HeapTurn> turn;
            if (heap_locks_.load(std::memory_order_acquire)) turn.emplace(*this,name,call,t);
            result = vm_.dispatch(name,call);
        }
        if (!result && routes.has(Route::StreamFiles))
            if (const auto index = process_.standard_stream(call.arg(0))) result = file_api_.stream(name,call,*index);
        if (!result && routes.has(Route::Files)) {
            result = file_api_.dispatch(name,call);
            // An alerted completion wait runs the queued APCs before it returns.
            const bool alerted = name == "GetQueuedCompletionStatusEx" ? !*result && call.error() == 192 :
                                 name == "NtRemoveIoCompletionEx" && *result == 0xc0;
            if (alerted) {
                const auto error = call.error();
                threads_.test_alert(call);
                call.error(error);
            }
        }
    }
    // Rarely used CRT services come last: the hot handlers above never scan their tables.
    if (!result && routes.has(Route::CrtExtra)) result = crt_extra_api(name,call,t,library);
    if (!result && routes.has(Route::CxxSupport) && cxx_support_api(name,call,t,library)) return; // completes or raises itself
    if (!result) result = fallback_services::dispatch(library,name,call);
    // Not a file: the request alone tells the outcome.
    if (!result && name == "GetOverlappedResult") {
        result = CoreOps::overlapped_result(*this,call,t,timed);
        if (t.exited) return;
    }
    // Every handle table declined the handle: report it as invalid.
    if (!result && (library == "kernel32.dll" || library == "kernelbase.dll")) {
        static constexpr std::string_view handle_services[]{
            "ReadFile","WriteFile","DuplicateHandle","GetHandleInformation","SetHandleInformation",
            "GetFileType","FlushFileBuffers","SetEndOfFile","GetFileInformationByHandle","GetFileSize",
            "GetFileSizeEx","SetFilePointer","SetFilePointerEx","LockFile","LockFileEx","UnlockFile",
            "UnlockFileEx","GetFileTime","SetFileTime","CancelIo","CancelIoEx",
            "ConnectNamedPipe","DisconnectNamedPipe","PeekNamedPipe","TransactNamedPipe","GetNamedPipeInfo",
            "SetNamedPipeHandleState","GetNamedPipeHandleStateA","GetNamedPipeHandleStateW",
            "GetNamedPipeClientProcessId","GetNamedPipeServerProcessId"};
        if (std::ranges::find(handle_services,name) != std::end(handle_services)) {
            call.error(6);
            result = name == "GetFileSize" || name == "SetFilePointer" ? 0xffffffff : 0;
        }
    }
    if (!result) throw std::runtime_error("unimplemented Win64 service " + std::string(library) + "!" + std::string(name));
    if (co_wait) {
        const auto value = static_cast<unsigned>(*result);
        if (value == 0x102) result = 0x80010115u; // RPC_S_CALLPENDING
        else if (value == 0xffffffffu) {
            const auto error = memory_.read<unsigned>(t.cpu.gs_base + 0x68);
            result = error ? 0x80070000u | (error & 0xffff) : 0x80004005u;
        } else {
            memory_.write<std::uint32_t>(co_wait_index,value);
            result = 0;
        }
    }
    if (nt_wait && static_cast<unsigned>(*result) == 0xffffffffu) {
        const auto error = memory_.read<unsigned>(t.cpu.gs_base + 0x68);
        result = error == 6 ? 0xc0000008u : 0xc0000001u;
    }
    if (options_.trace) std::fprintf(stderr, "[%llx]   -> %.*s = %llx (error %u)\n",
        static_cast<unsigned long long>(t.cpu.gs_base >> 20), int(name.size()), name.data(),
        static_cast<unsigned long long>(*result), memory_.read<unsigned>(t.cpu.gs_base + 0x68));
    if (!t.exited) t.complete(*result);
}

} // namespace transmute::win64
