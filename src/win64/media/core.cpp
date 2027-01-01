#include "win64/runtime/export_index.hpp"
#include "win64/media/core.hpp"
#include "win64/media/media.hpp"
#include "win64/media/wave.hpp"

#include "win64/runtime/com.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <chrono>

namespace transmute::win64::media {
namespace {

// Each nested service owns its pending releases, including across guest callbacks.
struct ServiceScope;
constinit thread_local ServiceScope* active{};
struct ServiceScope {
    Context& context;
    std::vector<Va> dropped;
    ServiceScope* saved;

    explicit ServiceScope(Context& c) : context(c), saved(std::exchange(active, this)) {}
    ~ServiceScope() { active = saved; }
};

Va query_interface(Object& self, Context& x) {
    const auto id = x.arg(1), out = x.arg(2);
    if (!out) return e_pointer;
    if (!id) return e_pointer;
    if (self.outer) return x.invoke(self.outer, 0, id, out);
    return self.query(x, x.memory.read<Guid>(id), out);
}
Va add_ref(Object& self, Context& x) {
    auto& root = self.root();
    if (root.outer) return x.invoke(root.outer, 1);
    return &root == &self ? self.add_ref(x.arg(0)) : root.add_ref();
}
Va release(Object& self, Context& x) {
    auto& root = self.root();
    if (root.outer) return x.invoke(root.outer, 2);
    return &root == &self ? x.core.release(x, self, x.arg(0)) : x.core.release(x, root);
}
Va inner_query(Object& self, Context& x) {
    if (!x.arg(2)) return e_pointer;
    const auto id = x.id(1);
    if (id != iid_unknown) return self.query(x, id, x.arg(2));
    self.add_ref();
    x.memory.write(x.arg(2), x.arg(0));
    return s_ok;
}
Va inner_add_ref(Object& self, Context&) { return self.add_ref(); }
Va inner_release(Object& self, Context& x) { return x.core.release(x, self); }

constexpr Method unknown_methods[] = {
    {"QueryInterface", query_interface}, {"AddRef", add_ref}, {"Release", release}
};
constexpr Method inner_methods[] = {
    {"QueryInterface", inner_query}, {"AddRef", inner_add_ref}, {"Release", inner_release}
};
// The IUnknown an aggregate gives its outer object.
const Interface inner_unknown{"InnerUnknown", iid_unknown, nullptr, {}};

struct Locked {
    std::mutex& mutex;
    explicit Locked(std::mutex& m) : mutex(m) { mutex.lock(); }
    ~Locked() { mutex.unlock(); }
};
// Ends a service whose thread ended in a callback, as a loop in it would never finish.
struct Stopped {};

struct Unlocked {
    std::mutex& mutex;
    ServiceScope* saved;
    explicit Unlocked(std::mutex& m) : mutex(m), saved(std::exchange(active, nullptr)) { mutex.unlock(); }
    ~Unlocked() { mutex.lock(); active = saved; }
};

} // namespace

Context* current() noexcept { return active ? &active->context : nullptr; }

// ---- References --------------------------------------------------------

Ptr Ptr::add(Context& x, Va borrowed) {
    if (borrowed) x.add_ref(borrowed);
    return take(borrowed);
}

void Ptr::reset() noexcept {
    if (const auto p = std::exchange(p_, 0); p && active) active->dropped.push_back(p);
}

// ---- Input -------------------------------------------------------------

void InputFeed::publish(const InputEvent& event) {
    std::vector<Va> events;
    {
        std::lock_guard lock(mutex);
        for (const auto& l : listeners_)
            if (const auto e = l->receive(event)) events.push_back(e);
    }
    for (const auto e : events) signal(e);
}
void InputFeed::add(std::shared_ptr<Listener> listener) {
    std::lock_guard lock(mutex);
    listeners_.push_back(std::move(listener));
}
void InputFeed::remove(const Listener& listener) {
    std::lock_guard lock(mutex);
    std::erase_if(listeners_, [&](const auto& l) { return l.get() == &listener; });
}

// ---- Objects -----------------------------------------------------------

Va Object::pointer(const Interface& type) const {
    for (std::size_t i = 1; i < faces_.size(); ++i)
        for (const auto* t = faces_[i]; t; t = t->base)
            if (t == &type) return block_ + 8 * i;
    return 0;
}

Dword* Object::count(Va face) {
    const auto index = counter(*faces_[(face - block_) / 8]);
    return index < 0 ? nullptr : &counts_[index];
}

Dword Object::add_ref(Va face) {
    ++references_;
    auto* own = count(face);
    return own ? ++*own : references_;
}

Dword Object::query(Context& x, const Guid& id, Va out) {
    if (!out) return e_pointer;
    x.memory.write(out, Va{});
    for (std::size_t i = 1; i < faces_.size(); ++i) {
        if (!offers(*faces_[i])) continue;
        bool match = id == iid_unknown && i == 1;
        for (const auto* t = faces_[i]; t && !match; t = t->base) match = t->id == id;
        if (!match) continue;
        const auto pointer = block_ + 8 * i;
        if (auto& r = root(); r.outer && !counts_inner()) x.invoke(r.outer, 1);
        else if (&r == this) add_ref(pointer);
        else r.add_ref();
        x.memory.write(out, pointer);
        return s_ok;
    }
    return Dword(query_other(x, id, out));
}

void Core::attach(const std::shared_ptr<Object>& object) {
    auto& o = *object;
    o.faces_ = o.interfaces();
    o.faces_.insert(o.faces_.begin(), &inner_unknown);
    o.block_ = vm.allocate(8 * o.faces_.size() + o.data_size(), true);
    if (!o.block_) throw std::bad_alloc();
    for (std::size_t i = 0; i < o.faces_.size(); ++i) {
        memory.write(o.block_ + 8 * i, vtable(*o.faces_[i]));
        objects_[o.block_ + 8 * i] = {object, unsigned(i)};
    }
}

Object* Core::find(Va pointer, unsigned* face) const {
    const auto it = objects_.find(pointer);
    if (it == objects_.end()) return nullptr;
    if (face) *face = it->second.second;
    return it->second.first.get();
}

std::shared_ptr<Object> Core::share(Va pointer) const {
    const auto it = objects_.find(pointer);
    return it == objects_.end() ? nullptr : it->second.first;
}

Dword Core::release(Context& x, Object& object) {
    if (!object.references_) return 0;
    if (--object.references_) return object.references_;
    object.references_ = 1;
    if (object.reclaimed(x)) return 0;
    const auto keep = object.shared_from_this();
    // Calls made while closing may take and drop references of their own.
    object.references_ = 0x40000000;
    object.closing(x);
    object.references_ = 0;
    detach(object);
    for (const auto& part : std::exchange(object.parts_, {})) detach(*part);
    return 0;
}

void Core::detach(Object& object) {
    for (std::size_t i = 0; i < object.faces_.size(); ++i) objects_.erase(object.block_ + 8 * i);
    vm.release(object.block_);
}

Dword Core::release(Context& x, Object& object, Va face) {
    auto* own = object.count(face);
    if (!own) {
        const auto left = release(x, object);
        if (left) object.released(x);
        return left;
    }
    if (!*own) return 0;
    const auto left = --*own;
    release(x, object);
    return left;
}

Va Core::vtable(const Interface& type) {
    auto& table = vtables_[&type];
    if (table) return table;
    std::vector<std::pair<std::string, Method>> entries;
    const auto collect = [&](auto&& self, const Interface& t) -> void {
        if (t.base) self(self, *t.base);
        for (const auto& m : t.methods) entries.emplace_back("MEDIA:" + std::string(t.name) + '.' + std::string(m.name), m);
    };
    if (!type.bare) for (const auto& m : &type == &inner_unknown ? inner_methods : unknown_methods)
        entries.emplace_back((&type == &inner_unknown ? "MEDIA:InnerUnknown." : "MEDIA:IUnknown.") + std::string(m.name), m);
    collect(collect, type);
    const auto address = vm.allocate(8 * entries.size(), true);
    if (!address) throw std::bad_alloc();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        methods_.insert(entries[i]);
        memory.write(address + 8 * i, service("media", entries[i].first));
    }
    return table = address;
}

const Method* Core::method(Name name) const {
    const auto it = methods_.find(std::string(name));
    return it == methods_.end() ? nullptr : &it->second;
}

Va Core::service(Name library, Name name) {
    auto& address = services_[std::string(library) + '!' + std::string(name)];
    if (!address) address = register_service(library, name);
    return address;
}

// ---- Context -----------------------------------------------------------

void Context::outside(const std::function<void()>& body) {
    Unlocked unlocked(core.mutex);
    body();
}
Va Context::guest(Va target, std::span<const Va> args) {
    Unlocked unlocked(core.mutex);
    const auto result = call.callback(target, args);
    if (call.exited()) throw Stopped{};
    return result;
}

Va Context::invoke_fp(Va object, unsigned slot, std::initializer_list<Va> args, const CallbackFp& layout) {
    std::vector<Va> all{object};
    all.insert(all.end(), args);
    const auto target = memory.read<Va>(memory.read<Va>(object) + 8 * slot);
    Unlocked unlocked(core.mutex);
    const auto result = call.callback_fp(target, all, layout);
    if (call.exited()) throw Stopped{};
    return result;
}

std::u16string Context::text(Va address, bool wide) const {
    return wide ? call.wide(address) : Text::decode_bytes(ansi_page, call.narrow(address));
}

Dword Context::query(Va object, const Guid& id, Ptr& out) {
    out.reset();
    Scratch cell(*this, 24);
    memory.write(cell + 8, id);
    const auto hr = Dword(invoke(object, 0, cell + 8, cell));
    if (!failed(hr)) out = Ptr::take(memory.read<Va>(cell));
    return hr;
}

void Context::add_ref(Va object) {
    auto* ours = core.find(object);
    if (!ours || ours->root().outer) invoke(object, 1);
    else if (ours->owner) ours->owner->add_ref();
    else ours->add_ref(object);
}

void Context::release(Va object) {
    auto* ours = core.find(object);
    if (!ours || ours->root().outer) invoke(object, 2);
    else if (ours->owner) core.release(*this, *std::shared_ptr(ours->owner));
    else core.release(*this, *ours, object);
}

void Context::settle() {
    if (!active) return;
    auto& dropped = active->dropped;
    while (!dropped.empty()) {
        const auto p = dropped.back();
        dropped.pop_back();
        release(p);
    }
}

Va Context::give(Va out, const std::shared_ptr<Object>& object, const Interface& type) {
    const auto face = object->pointer(type);
    if (auto* own = object->count(face)) ++*own;
    memory.write(out, face);
    return s_ok;
}

Dword Context::give(Va out, const std::shared_ptr<Object>& object, const Guid& id) {
    const auto hr = object->query(*this, id, out);
    core.release(*this, *object);
    return hr;
}

Va Context::spawn(std::function<void(Context&)> body) {
    const auto token = core.next_token++;
    core.jobs[token] = std::move(body);
    const auto thread = kernel("CreateThread", 0, 0, core.service("media", "MEDIA:Thread"), token, 0, 0);
    if (!thread) core.jobs.erase(token);
    return thread;
}

Va Context::task_alloc(std::size_t size) {
    const auto p = system("ole32.dll", "CoTaskMemAlloc", size);
    if (!p) throw std::bad_alloc();
    return p;
}
void Context::task_free(Va address) { system("ole32.dll", "CoTaskMemFree", address); }
Va Context::task_string(std::u16string_view text) {
    const auto p = task_alloc(2 * text.size() + 2);
    memory.write(p, text.data(), 2 * text.size());
    memory.write<char16_t>(p + 2 * text.size(), 0);
    return p;
}

Scratch::Scratch(VirtualMemory& vm, std::size_t size) : vm_(&vm), address_(vm.allocate(size, true)) {
    if (!address_) throw std::bad_alloc();
}
Scratch::Scratch(Context& x, std::size_t size) : Scratch(x.core.vm, size) {}

namespace {
extern const Interface factory_type;
struct Factory : Object {
    const Class& made;
    explicit Factory(const Class& c) : made(c) {}
    std::vector<const Interface*> interfaces() const override { return {&factory_type}; }
    Va CreateInstance(Context& x) {
        if (!x.arg(3)) return e_invalid_arg;
        x.put(3, Va{0});
        if (x.arg(1)) return class_no_aggregation;
        return x.give(x.arg(3), made.create(x), x.id(2));
    }
    Va LockServer(Context&) { return s_ok; }
};
constexpr Method factory_methods[] = {MEDIA_METHOD(Factory, CreateInstance), MEDIA_METHOD(Factory, LockServer)};
constexpr Interface factory_type{"MediaClassFactory", guid(1, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}), nullptr, factory_methods};
} // namespace

Va class_object(Context& x, std::span<const Class> classes) {
    if (!x.arg(2)) return e_invalid_arg;
    x.put(2, Va{0});
    const auto found = std::ranges::find(classes, x.id(0), &Class::id);
    if (found == classes.end()) return 0x80040111; // CLASS_E_CLASSNOTAVAILABLE
    return x.give(x.arg(2), x.core.make<Factory>(*found), x.id(1));
}

std::u16string widen(Name text) { return {text.begin(), text.end()}; }

Dword now_ms() {
    using namespace std::chrono;
    return Dword(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void put_text(Memory& m, Va out, std::size_t limit, std::u16string_view text, bool wide) {
    if (!out || !limit) return;
    if (wide) {
        text = text.substr(0, limit - 1);
        m.write(out, text.data(), 2 * text.size());
        m.write<char16_t>(out + 2 * text.size(), 0);
    } else {
        const auto bytes = Text::encode_bytes(ansi_page, text).substr(0, limit - 1);
        m.write(out, bytes.data(), bytes.size());
        m.write<char>(out + bytes.size(), 0);
    }
}

namespace {

std::span<const std::span<const Export>> export_tables() {
    static const std::array tables{vfw_exports(), drawdib_exports(), acm_exports(), avifile_exports(), wave_exports(), midi_exports(), winmm_exports(), joystick_exports(),
                                   mmio_exports(), mci_exports(), mciwnd_exports(), capture_exports(), dinput_exports(), xinput_exports(),
                                   mf_attribute_exports(), mf_type_exports(), mf_queue_exports(), mf_buffer_exports(), mf_picture_exports(),
                                   mf_transform_exports(), mf_reader_exports(), mf_sink_exports(), mf_writer_exports(), mf_stream_exports(),
                                   mf_presentation_exports(), mf_source_exports(), mf_clock_exports(), mf_topology_exports(), mf_loader_exports(),
                                   mf_grabber_exports(), mf_sequencer_exports(), mf_session_exports(), mf_audio_renderer_exports(),
                                   mf_video_renderer_exports(), evr_surface_exports(), evr_host_exports(), mfplay_exports(), propsys_exports(),
                                   dmo_exports(), dxva2_exports(), dsound_exports(), xaudio2_exports(), xapo_exports(), x3daudio_exports(), mmdevice_exports(), ds::ds_exports(), ds::ds_window_exports(),
                                   am::am_exports()};
    return tables;
}
std::span<const std::span<const Class>> class_tables() {
    static const std::array tables{avifile_classes(), dinput_classes(), mf_source_classes(), mf_transform_classes(), mf_reader_classes(), dsound_classes(), dsound_effect_classes(),
                                   xaudio2_classes(), xapo_classes(), mmdevice_classes(), network_list_classes(),
                                   ds::ds_sample_classes(), ds::ds_clock_classes(), ds::ds_seeking_classes(), ds::ds_source_classes(), ds::ds_split_classes(), ds::ds_device_classes(), ds::ds_graph_classes(),
                                   ds::ds_decoder_classes(), ds::ds_dmo_classes(), ds::ds_grabber_classes(), ds::ds_capture_classes(), ds::ds_mux_classes(),
                                   ds::ds_compressor_classes(), ds::ds_sound_renderer_classes(), ds::ds_video_renderer_classes(), ds::ds_vmr_classes(),
                                   ds::ds_evr_classes(), evr_host_classes(), am::am_classes()};
    return tables;
}

const Export* find_export(Name library, Name name) {
    if (!Media::system_library(library)) return nullptr;
    static const ExportIndex<Export> index(export_tables());
    // Some DLLs share exports across tables. As before, the first wins.
    return index.find(library,name,[](const Export&, bool) {});
}

} // namespace
} // namespace transmute::win64::media

namespace transmute::win64 {
using namespace media;

struct Media::Impl : Core {
    using Core::Core;

    // Runs `body` as a service: under the lock, then with the references it dropped released.
    template<class F> Va serve(Call& call, F body) {
        Locked locked(mutex);
        Context x(*this, call);
        ServiceScope scope(x);
        try {
            const Va result = body(x);
            x.settle();
            return result;
        } catch (const Stopped&) {
            return 0;
        }
    }
};

Media::Media(Memory& memory, VirtualMemory& vm, bool instant_audio, std::string controllers)
    : memory_(memory), vm_(vm), instant_audio_(instant_audio), controllers_(std::move(controllers)) {}
Media::~Media() = default;

Media::Impl& Media::state() {
    if (ready_.load(std::memory_order_acquire)) return *impl_;
    std::call_once(once_, [this] {
        impl_ = std::make_unique<Impl>(memory_, vm_);
        impl_->instant_audio = instant_audio_;
        impl_->controllers = std::move(controllers_);
        impl_->register_service = std::move(register_service_);
        impl_->input.signal = std::move(signal_);
        impl_->claim_input = std::move(claim_);
        ready_.store(true, std::memory_order_release);
    });
    return *impl_;
}

void Media::bind(std::function<Va(Name, Name)> register_service) {
    (impl_ ? impl_->register_service : register_service_) = std::move(register_service);
}
void Media::bind_input_signal(std::function<void(Va)> set_event) {
    (impl_ ? impl_->input.signal : signal_) = std::move(set_event);
}
void Media::bind_input_claim(std::function<void(bool, Va)> claim) {
    (impl_ ? impl_->claim_input : claim_) = std::move(claim);
}

// Input arrives under the USER lock. There can be no listeners before
// the first media call, and publishing must never wait for the Core lock.
void Media::input(const InputEvent& event) {
    if (ready_.load(std::memory_order_acquire)) impl_->input.publish(event);
}

AudioStats Media::audio_statistics() const {
    if (!ready_.load(std::memory_order_acquire)) return {};
    std::lock_guard lock(impl_->mutex);
    const auto* output = impl_->find_state<AudioOutput>();
    return output ? AudioStats{output->frames, output->checksum} : AudioStats{};
}

bool Media::system_library(Name library) {
    constexpr Name names[] = {"winmm.dll", "avicap32.dll", "propsys.dll", "msvfw32.dll", "msacm32.dll", "avifil32.dll", "dinput.dll", "dinput8.dll",
                              "xinput1_1.dll", "xinput1_2.dll", "xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll",
                              "mfplat.dll", "mf.dll", "evr.dll", "mfreadwrite.dll", "mfplay.dll", "mfsrcsnk.dll", "rtworkq.dll", "msdmo.dll", "dxva2.dll", "dsound.dll",
                              "mmdevapi.dll", "quartz.dll", "amstream.dll", "devenum.dll", "qedit.dll", "qcap.dll", "xaudio2_7.dll", "xaudio2_8.dll", "xaudio2_9.dll", "xapofx1_1.dll", "xapofx1_2.dll", "xapofx1_3.dll",
                              "xapofx1_4.dll", "xapofx1_5.dll", "x3daudio1_0.dll", "x3daudio1_1.dll", "x3daudio1_2.dll", "x3daudio1_3.dll", "x3daudio1_4.dll",
                              "x3daudio1_5.dll", "x3daudio1_6.dll", "x3daudio1_7.dll"};
    return std::ranges::find(names, library) != std::end(names);
}

bool Media::exported(Name library, Name name) { return find_export(library, name); }

Name Media::ordinal(Name library, unsigned number) {
    if (!system_library(library)) return {};
    for (const auto table : export_tables())
        for (const auto& e : table)
            if (e.ordinal == number && e.library == library) return e.name;
    return {};
}

void Media::add_classes(Com& com) {
    for (const auto table : class_tables())
        for (const auto& c : table)
            com.add_aggregate_class(c.id, [this, &c](Call& call, const Guid& iid, Va outer, Va out) {
                return unsigned(state().serve(call, [&](Context& x) -> Va {
                    if (outer && !c.aggregates) return class_no_aggregation;
                    const auto object = c.create(x);
                    if (!object) return e_out_of_memory;
                    if (!outer) return x.give(out, object, iid);
                    if (iid == iid_unknown && c.ignores_outer) return x.give(out, object, iid);
                    object->outer = outer;
                    if (iid == iid_unknown) { // the inner IUnknown takes the first reference
                        x.memory.write(out, object->block());
                        return s_ok;
                    }
                    x.memory.write(out, Va{});
                    x.core.release(x, *object);
                    return e_no_interface;
                }));
            });
}

std::optional<Va> Media::dispatch(Name library, Name name, Call& call) {
    if (name.starts_with("MEDIA:")) {
        return state().serve(call, [&](Context& x) -> Va {
            if (name == "MEDIA:Thread") {
                const auto it = x.core.jobs.find(x.arg(0));
                if (it == x.core.jobs.end()) return 0;
                const auto body = std::move(it->second);
                x.core.jobs.erase(it);
                body(x);
                return 0;
            }
            const auto* method = x.core.method(name);
            const auto self = x.core.share(x.arg(0));
            // A late Release of a dead object is a common program error.
            if (!self) return name.ends_with(".Release") ? Va{0xffffffff} : name.ends_with(".AddRef") ? Va{} : Va{e_pointer};
            if (!method || !method->call) return e_not_impl;
            return method->call(*self, x);
        });
    }
    const auto* e = find_export(library, name);
    if (!e) return std::nullopt;
    return state().serve(call, [&](Context& x) { return e->call(x); });
}

} // namespace transmute::win64
