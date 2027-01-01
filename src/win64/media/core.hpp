#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/input_event.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// The object model of the multimedia DLLs.
//
// Exports are functions of a Context: the guest call being served plus the
// shared state. COM objects are C++ objects that own a small guest block with
// one vtable pointer per interface. One mutex guards everything and is held
// while a service runs; Context::guest releases it around every call into the
// guest, so state may change across such a call, but the objects a method
// uses stay alive until it returns.
namespace transmute::win64::media {

using Byte = std::uint8_t;
using Word = std::uint16_t;
using Dword = std::uint32_t;
using Long = std::int32_t;
using Name = std::string_view;
using Guid = std::array<Byte, 16>;

constexpr Guid guid(Dword a, Word b, Word c, std::array<Byte, 8> d) {
    Guid g{Byte(a), Byte(a >> 8), Byte(a >> 16), Byte(a >> 24), Byte(b), Byte(b >> 8), Byte(c), Byte(c >> 8)};
    for (std::size_t i = 0; i < 8; ++i) g[8 + i] = d[i];
    return g;
}
constexpr Dword fourcc(char a, char b, char c, char d) {
    return Byte(a) | Dword(Byte(b)) << 8 | Dword(Byte(c)) << 16 | Dword(Byte(d)) << 24;
}
// Subtypes made from a FOURCC or WAVEFORMATEX tag share this tail.
constexpr Guid media_guid(Dword code) { return guid(code, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}); }
constexpr Dword first_dword(const Guid& g) { return g[0] | Dword(g[1]) << 8 | Dword(g[2]) << 16 | Dword(g[3]) << 24; }

constexpr Guid null_guid{};
constexpr Guid iid_unknown = guid(0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46});

constexpr Dword s_ok = 0, s_false = 1, e_not_impl = 0x80004001, e_no_interface = 0x80004002, e_pointer = 0x80004003,
                e_abort = 0x80004004, e_fail = 0x80004005, e_unexpected = 0x8000ffff, e_out_of_memory = 0x8007000e,
                e_invalid_arg = 0x80070057, e_handle = 0x80070006, e_access_denied = 0x80070005,
                class_no_aggregation = 0x80040110, class_not_registered = 0x80040154;
constexpr bool failed(Dword hr) { return hr >> 31; }
constexpr Dword hresult(Dword win32) { return win32 ? 0x80070000 | (win32 & 0xffff) : 0; }

constexpr Dword infinite = 0xffffffff;
constexpr unsigned ansi_page = 65001; // what GetACP returns

class Context;
class Core;
class Object;

struct Method {
    Name name;
    Va (*call)(Object&, Context&); // null: the method answers E_NOTIMPL
};

struct Interface {
    Name name;
    Guid id;
    const Interface* base; // null: IUnknown
    std::span<const Method> methods; // after those of `base`
    bool bare{}; // a C++ class of the API without the methods of IUnknown
};

// Adapts a member function of the class that implements an interface.
template<class T, Va (T::*F)(Context&)> Va bound(Object& object, Context& x) { return (dynamic_cast<T&>(object).*F)(x); }
#define MEDIA_METHOD(T, method) ::transmute::win64::media::Method{#method, &::transmute::win64::media::bound<T, &T::method>}
#define MEDIA_MISSING(method) ::transmute::win64::media::Method{#method, nullptr}

// An owned reference to a guest COM interface. Dropping one queues the
// Release, which runs when the current service is about to return.
class Ptr {
    Va p_{};
public:
    Ptr() = default;
    Ptr(std::nullptr_t) {}
    static Ptr take(Va owned) { Ptr p; p.p_ = owned; return p; }
    static Ptr add(Context& x, Va borrowed); // calls AddRef
    Ptr(Ptr&& o) noexcept : p_(std::exchange(o.p_, 0)) {}
    Ptr& operator=(Ptr&& o) noexcept {
        if (this != &o) { reset(); p_ = std::exchange(o.p_, 0); }
        return *this;
    }
    ~Ptr() { reset(); }
    void reset() noexcept;
    Va get() const { return p_; }
    Va detach() { return std::exchange(p_, 0); }
    explicit operator bool() const { return p_ != 0; }
};

class Object : public std::enable_shared_from_this<Object> {
public:
    virtual ~Object() = default;

    // The interfaces in block order. The first answers for IUnknown.
    virtual std::vector<const Interface*> interfaces() const = 0;
    // Interfaces that are not simply part of the object, before E_NOINTERFACE.
    virtual Va query_other(Context&, const Guid&, Va /*out*/) { return e_no_interface; }
    // Hides an interface that depends on the state of the object.
    virtual bool offers(const Interface&) const { return true; }
    // AVIFile's classes answer an aggregate's QueryInterface with a reference
    // on the inner object, which their users know and correct.
    virtual bool counts_inner() const { return false; }
    // Guest bytes right after the last interface, for objects whose layout is public.
    virtual std::size_t data_size() const { return 0; }
    // DirectSound counts the references of its interfaces apart: the number
    // of the counter a face uses, below six. The object lives while any is
    // not zero, and an interface that dropped to zero can be taken up again
    // until then. Everything else has one count.
    virtual int counter(const Interface&) const { return -1; }
    // The guest dropped a reference and there are others.
    virtual void released(Context&) {}
    // The last reference is gone, but someone may take the object over: true
    // when they did, together with the one reference it has now.
    virtual bool reclaimed(Context&) { return false; }
    // The last reference is gone. The object still answers calls.
    virtual void closing(Context&) {}

    Va block() const { return block_; }
    Va pointer(const Interface& type) const;       // borrowed
    Va unknown() const { return block_ + 8; }
    Dword references() const { return references_; }
    Dword add_ref() { return ++references_; }
    // Through one interface. Returns what the guest is told.
    Dword add_ref(Va face);

    Dword query(Context& x, const Guid& id, Va out);         // on the object itself
    Va outer{};                                    // the controlling IUnknown of an aggregate
    // An object made by Core::part has no count of its own, as the pins of a
    // filter: its references are references to the owner, which keeps it.
    std::shared_ptr<Object> owner;
    Object& root() { return owner ? *owner : *this; }

private:
    friend class Core;
    friend class Context;
    std::vector<std::shared_ptr<Object>> parts_;
    Dword* count(Va face); // null when there is only the common one
    Va block_{};
    Dword references_{1};
    std::array<Dword, 6> counts_{}; // by counter()
    std::vector<const Interface*> faces_;
};

struct Export {
    Name library, name;
    Va (*call)(Context&);
    unsigned ordinal{};
};

struct Class {
    Guid id;
    // Creates the object; the caller asks it for the wanted interface.
    std::shared_ptr<Object> (*create)(Context&);
    bool aggregates{true};
    bool ignores_outer{}; // made as part of another object it stays on its own
};

// DllGetClassObject for some classes: the class, the interface and where to put it.
Va class_object(Context& x, std::span<const Class> classes);

// Guest memory owned by the service.
class Scratch {
    VirtualMemory* vm_;
    Va address_;
public:
    Scratch(VirtualMemory& vm, std::size_t size);
    Scratch(Context& x, std::size_t size);
    Scratch(Scratch&& o) noexcept : vm_(o.vm_), address_(std::exchange(o.address_, 0)) {}
    Scratch& operator=(Scratch&& o) noexcept {
        std::swap(vm_, o.vm_);
        std::swap(address_, o.address_);
        return *this;
    }
    ~Scratch() { if (address_) vm_->release(address_); }
    operator Va() const { return address_; }
};

// Module state that outlives a call. Each part keeps its own, found by type.
struct State { virtual ~State() = default; };

// Hands keys and mouse actions to whoever reads devices. USER calls it with
// its own lock held, so listeners have a lock of their own and never take
// the one of Core.
class InputFeed {
public:
    struct Listener {
        virtual ~Listener() = default;
        // Returns an event to set, or zero.
        virtual Va receive(const InputEvent& event) = 0;
    };
    std::mutex mutex; // guards the listeners too
    std::function<void(Va event)> signal;

    void publish(const InputEvent& event);
    void add(std::shared_ptr<Listener> listener);
    void remove(const Listener& listener);
private:
    std::vector<std::shared_ptr<Listener>> listeners_;
};

class Core {
public:
    Core(Memory& m, VirtualMemory& v) : memory(m), vm(v) {}

    Memory& memory;
    VirtualMemory& vm;
    std::mutex mutex;
    std::function<Va(Name, Name)> register_service;
    bool instant_audio{}; // buffers are done as soon as they are written
    std::string controllers; // where they are: nowhere, on the "host" or in a file. See controllers.hpp
    InputFeed input;
    // Keeps the messages of the mouse or the keyboard from a window.
    std::function<void(bool mouse, Va window)> claim_input;

    Va service(Name library, Name name);
    Va vtable(const Interface& type);
    const Method* method(Name name) const;

    template<class T, class... A> std::shared_ptr<T> make(A&&... args) {
        auto object = std::make_shared<T>(std::forward<A>(args)...);
        attach(object);
        return object;
    }
    // One that lives as long as `owner` does. The guest gets it by a query.
    template<class T, class... A> std::shared_ptr<T> part(Object& owner, A&&... args) {
        auto object = std::make_shared<T>(std::forward<A>(args)...);
        object->owner = owner.shared_from_this();
        attach(object);
        owner.parts_.push_back(object);
        return object;
    }
    // The same for an object whose interfaces depend on what it was given first.
    void adopt(const std::shared_ptr<Object>& object) { attach(object); }
    Object* find(Va pointer, unsigned* face = nullptr) const;
    std::shared_ptr<Object> share(Va pointer) const;
    // The implementation behind a guest interface pointer, if it is ours.
    template<class T> std::shared_ptr<T> as(Va pointer) const { return std::dynamic_pointer_cast<T>(share(pointer)); }

    template<class T> const T* find_state() const {
        auto it = states_.find(&typeid(T));
        return it == states_.end() ? nullptr : static_cast<const T*>(it->second.get());
    }
    template<class T> T& state() {
        auto& slot = states_[&typeid(T)];
        if (!slot) slot = std::make_unique<T>();
        return static_cast<T&>(*slot);
    }

    // Drops one of the object's own references.
    Dword release(Context& x, Object& object);
    // Drops one that the guest took through an interface.
    Dword release(Context& x, Object& object, Va face);

    std::map<Va, std::function<void(Context&)>> jobs; // bodies of threads not yet running
    Va next_token{0x4d000000};

private:
    void attach(const std::shared_ptr<Object>& object);
    void detach(Object& object);
    std::unordered_map<Va, std::pair<std::shared_ptr<Object>, unsigned>> objects_; // by interface pointer
    std::unordered_map<std::string, Va> services_;
    std::unordered_map<const Interface*, Va> vtables_;
    std::unordered_map<std::string, Method> methods_;
    std::map<const std::type_info*, std::unique_ptr<State>> states_;
};

class Context {
public:
    Context(Core& c, Call& k) : core(c), call(k), memory(k.memory) {}

    Core& core;
    Call& call;
    Memory& memory;

    // Arguments. For methods, argument 0 is the interface pointer.
    Va arg(unsigned i) const { return call.arg(i); }
    Dword u32(unsigned i) const { return Dword(call.arg(i)); }
    Long i32(unsigned i) const { return Long(call.arg(i)); }
    Guid id(unsigned i) const { return memory.read<Guid>(call.arg(i)); }
    std::u16string text(Va address, bool wide) const;
    template<class T> bool put(unsigned i, const T& value) const {
        if (!call.arg(i)) return false;
        memory.write(call.arg(i), value);
        return true;
    }

    // Calls into the guest, with the lock released.
    Va guest(Va target, std::initializer_list<Va> args) { return guest(target, std::span(args.begin(), args.size())); }
    Va guest(Va target, std::span<const Va> args);
    // Entry points of the system DLLs, ours included.
    template<class... A> Va system(Name library, Name name, const A&... args) {
        return guest(core.service(library, name), {Va(args)...});
    }
    template<class... A> Va user(Name name, const A&... args) { return system("user32.dll", name, args...); }
    template<class... A> Va gdi(Name name, const A&... args) { return system("gdi32.dll", name, args...); }
    template<class... A> Va kernel(Name name, const A&... args) { return system("kernel32.dll", name, args...); }
    // Method `slot` of any COM object.
    template<class... A> Va invoke(Va object, unsigned slot, const A&... args) {
        return guest(memory.read<Va>(memory.read<Va>(object) + 8 * slot), {object, Va(args)...});
    }
    // The same with floating-point arguments, given as their bits. `layout`
    // counts the object as the first argument.
    Va invoke_fp(Va object, unsigned slot, std::initializer_list<Va> args, const CallbackFp& layout);
    Dword query(Va object, const Guid& id, Ptr& out);
    Ptr query(Va object, const Guid& id) { Ptr p; query(object, id, p); return p; }
    void add_ref(Va object);
    void release(Va object);
    // Runs the releases queued so far, for services that go on for long.
    void settle();
    // Hands the reference make() returned to the guest.
    Va give(Va out, const std::shared_ptr<Object>& object, const Interface& type);
    // The same through QueryInterface, dropping that reference.
    Dword give(Va out, const std::shared_ptr<Object>& object, const Guid& id);

    // Runs `body` with the lock released.
    void outside(const std::function<void()>& body);

    // Kernel events, so that waits end when the thread or process does.
    Va make_event(bool manual, bool set = false) { return kernel("CreateEventW", 0, manual, set, 0); }
    void set_event(Va event) { kernel("SetEvent", event); }
    void reset_event(Va event) { kernel("ResetEvent", event); }
    void close(Va handle) { if (handle) kernel("CloseHandle", handle); }
    // True when the object was signaled in time.
    bool wait(Va handle, Dword milliseconds) { return !Dword(kernel("WaitForSingleObject", handle, milliseconds)); }
    void sleep(Dword milliseconds) { kernel("Sleep", milliseconds); }
    // Runs `body` on a new guest thread and returns the thread's handle.
    Va spawn(std::function<void(Context&)> body);

    // CoTaskMemAlloc and friends.
    Va task_alloc(std::size_t size);
    void task_free(Va address);
    Va task_string(std::u16string_view text);

    void error(Dword code) { call.error(code); }
};

// The context of the service this host thread is running.
Context* current() noexcept;

std::u16string widen(Name text);
Dword now_ms();

// Reads a guest array.
template<class T> std::vector<T> read_array(const Memory& m, Va address, std::size_t count) {
    std::vector<T> out(count);
    if (count) m.read(address, out.data(), count * sizeof(T));
    return out;
}

// Copies a string into a guest buffer of `limit` characters, truncated and terminated.
void put_text(Memory& m, Va out, std::size_t limit, std::u16string_view text, bool wide);

// The parts, each in its own file.
std::span<const Export> vfw_exports();
std::span<const Export> drawdib_exports();
std::span<const Export> acm_exports();
std::span<const Export> avifile_exports();
std::span<const Export> wave_exports();
std::span<const Export> midi_exports();
std::span<const Export> winmm_exports();
std::span<const Export> joystick_exports();
std::span<const Export> mmio_exports();
std::span<const Export> mci_exports();
std::span<const Export> mciwnd_exports();
std::span<const Export> capture_exports();
std::span<const Export> dinput_exports();
std::span<const Export> xinput_exports();
std::span<const Export> mf_attribute_exports();
std::span<const Export> mf_type_exports();
std::span<const Export> mf_queue_exports();
std::span<const Export> mf_buffer_exports();
std::span<const Export> mf_picture_exports();
std::span<const Export> mf_transform_exports();
std::span<const Export> mf_reader_exports();
std::span<const Export> mf_sink_exports();
std::span<const Export> mf_writer_exports();
std::span<const Export> mf_stream_exports();
std::span<const Export> mf_presentation_exports();
std::span<const Export> mf_source_exports();
std::span<const Export> mf_clock_exports();
std::span<const Export> mf_topology_exports();
std::span<const Export> mf_loader_exports();
std::span<const Export> mf_grabber_exports();
std::span<const Export> mf_sequencer_exports();
std::span<const Export> mf_session_exports();
std::span<const Export> mf_audio_renderer_exports();
std::span<const Export> mf_video_renderer_exports();
std::span<const Export> evr_surface_exports();
std::span<const Export> evr_host_exports();
std::span<const Export> mfplay_exports();
std::span<const Export> propsys_exports();
std::span<const Export> dmo_exports();
std::span<const Export> dxva2_exports();
std::span<const Export> dsound_exports();
std::span<const Export> xaudio2_exports();
std::span<const Export> xapo_exports();
std::span<const Export> x3daudio_exports();
std::span<const Export> mmdevice_exports();
std::span<const Class> avifile_classes();
std::span<const Class> dinput_classes();
std::span<const Class> mf_source_classes();
std::span<const Class> mf_transform_classes();
std::span<const Class> mf_reader_classes();
std::span<const Class> dsound_classes();
std::span<const Class> dsound_effect_classes();
std::span<const Class> xaudio2_classes();
std::span<const Class> xapo_classes();
std::span<const Class> mmdevice_classes();
std::span<const Class> network_list_classes();
std::span<const Class> evr_host_classes();
namespace ds {
std::span<const Export> ds_exports();
std::span<const Export> ds_window_exports();
std::span<const Class> ds_sample_classes();
std::span<const Class> ds_clock_classes();
std::span<const Class> ds_seeking_classes();
std::span<const Class> ds_source_classes();
std::span<const Class> ds_split_classes();
std::span<const Class> ds_device_classes();
std::span<const Class> ds_graph_classes();
std::span<const Class> ds_decoder_classes();
std::span<const Class> ds_dmo_classes();
std::span<const Class> ds_grabber_classes();
std::span<const Class> ds_capture_classes();
std::span<const Class> ds_mux_classes();
std::span<const Class> ds_compressor_classes();
std::span<const Class> ds_sound_renderer_classes();
std::span<const Class> ds_video_renderer_classes();
std::span<const Class> ds_vmr_classes();
std::span<const Class> ds_evr_classes();
}
namespace am {
std::span<const Export> am_exports();
std::span<const Class> am_classes();
}

} // namespace transmute::win64::media
