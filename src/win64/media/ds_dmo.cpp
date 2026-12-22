#include "win64/media/ds.hpp"

#include <algorithm>

// The filter around a DirectX media object, with a pin for each of its streams.
namespace transmute::win64::media::ds {
namespace {

constexpr Dword e_rejected_at_end = vfw_error(0x22c);
constexpr Guid iid_media_object = guid(0xd8ad0f58, 0x5494, 0x4102, {0x97, 0xc5, 0xec, 0x79, 0x8e, 0x59, 0xbc, 0xf4});
constexpr Guid iid_media_buffer = guid(0x59eff8b9, 0x938c, 0x4a26, {0x82, 0xf2, 0x95, 0xcb, 0x84, 0xcd, 0xc8, 0x37});
constexpr Guid iid_persist_stream = guid(0x00000109, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46});

enum : unsigned { // methods of IMediaObject
    stream_count = 3, input_type_at = 6, output_type_at, set_input, set_output, input_size = 12, output_size, object_flush = 16, object_gap, allocate, release_all,
    process_input = 21, process_output,
};
enum : Dword { test_only = 1, clear_type = 2 };                                  // SetInputType
enum : Dword { data_sync = 1, data_time = 2, data_length = 4, data_more = 0x01000000 }; // of buffers
constexpr Dword discard_without_buffer = 1;

struct OutputData { Va buffer; Dword status, gap; Time start, length; };

// A sample as the object sees it. The sample learns its length when the object is done.
extern const Interface sample_buffer_type;
struct SampleBuffer : Object {
    Ptr sample;
    Dword length{};
    std::vector<const Interface*> interfaces() const override { return {&sample_buffer_type}; }
    void closing(Context&) override { sample.reset(); }
    Va SetLength(Context& x) {
        if (x.u32(1) > Dword(x.invoke(sample.get(), 4))) return e_invalid_arg;
        return length = x.u32(1), s_ok;
    }
    Va GetMaxLength(Context& x) { return x.put(1, Dword(x.invoke(sample.get(), 4))) ? s_ok : e_pointer; }
    Va GetBufferAndLength(Context& x) {
        if (!x.arg(1) && !x.arg(2)) return e_pointer;
        if (x.arg(1)) if (const auto hr = Dword(x.invoke(sample.get(), 3, x.arg(1))); failed(hr)) return hr;
        x.put(2, length);
        return s_ok;
    }
};
constexpr Method sample_buffer_methods[] = {MEDIA_METHOD(SampleBuffer, SetLength), MEDIA_METHOD(SampleBuffer, GetMaxLength), MEDIA_METHOD(SampleBuffer, GetBufferAndLength)};
constexpr Interface sample_buffer_type{"SampleMediaBuffer", iid_media_buffer, nullptr, sample_buffer_methods};

Ptr buffer_of(Context& x, Va sample, Dword length) {
    const auto b = x.core.make<SampleBuffer>();
    b->sample = Ptr::add(x, sample);
    b->length = length;
    return Ptr::take(b->pointer(sample_buffer_type));
}

struct Wrapper;

struct ObjectInput : InputPin {
    Dword index;
    ObjectInput(Dword i, std::u16string name) : InputPin(std::move(name)), index(i) {}
    Wrapper& wrapper() const;
    Dword accept(Context& x, const Format& f) override;
    std::vector<Format> formats(Context& x) override;
    Dword joined(Context& x) override;
    void parted(Context& x) override;
    Dword receive(Context& x, Va sample, SampleInfo& info) override;
    void format_changed(Context& x) override { joined(x); }
    Dword end_of_stream(Context& x) override;
    void begin_flush(Context& x) override;
    void end_flush(Context& x) override;
    void new_segment(Context& x) override;
    Va EndOfStream(Context& x) override { return ended && ready(x) == s_ok ? s_ok : InputPin::EndOfStream(x); }
    Va QualityNotify(Context&) override { return e_not_impl; }
    Va GetAllocatorRequirements(Context& x) override;
    // Samples are taken from anybody.
    Dword ready(Context& x) override { return peer || filter().state == State::stopped ? InputPin::ready(x) : flushing ? s_false : s_ok; }
};

struct ObjectOutput : OutputPin, Passing {
    Dword index;
    ObjectOutput(Dword i, std::u16string name) : OutputPin(std::move(name)), index(i) {}
    Wrapper& wrapper() const;
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &quality_type, &passing_seeking_type, &position_type}; }
    Va passing_pin() override;
    Va QualityNotify(Context&) override { return e_not_impl; }
    Dword accept(Context& x, const Format& f) override;
    std::vector<Format> formats(Context& x) override;
    Dword agree(Context& x) override;
    void buffers(Properties& wanted) override;
    void parted(Context& x) override;
    Properties needs;
};

extern const Interface wrapper_type, persist_stream_type;
struct Wrapper : Filter {
    Ptr inner;    // the IUnknown of the object, which this one aggregates
    Va object{};  // its IMediaObject. References to it are references to the filter, so none is held.
    std::array<Guid, 2> identity{}; // class and category
    std::vector<std::shared_ptr<ObjectInput>> in;
    std::vector<std::shared_ptr<ObjectOutput>> out;
    bool allocated{};
    int busy{};

    Wrapper() { class_id = class_dmo_wrapper; }
    std::vector<const Interface*> interfaces() const override { return {&filter_type, &wrapper_type, &persist_stream_type}; }
    Va query_other(Context& x, const Guid& id, Va result) override {
        if (!inner) return e_no_interface;
        Scratch cell(x, 16);
        x.memory.write(cell, id);
        return Dword(x.invoke(inner.get(), 0, cell, result));
    }
    void closing(Context& x) override {
        object = 0;
        inner.reset();
        Filter::closing(x);
    }

    Dword init(Context& x, const std::array<Guid, 2>& what) {
        if (inner) return e_unexpected;
        Scratch cells(x, 48);
        x.memory.write(cells, what[0]);
        x.memory.write(cells + 16, iid_unknown);
        x.memory.write(cells + 32, std::array<Va, 2>{});
        if (const auto hr = Dword(x.system("ole32.dll", "CoCreateInstance", cells, unknown(), 1, cells + 16, cells + 32)); failed(hr)) return hr;
        inner = Ptr::take(x.memory.read<Va>(cells + 32));
        {
            Ptr counted;
            if (const auto hr = x.query(inner.get(), iid_media_object, counted); failed(hr)) return inner.reset(), hr;
            object = counted.get();
        }
        x.settle();
        identity = what;
        if (const auto hr = Dword(x.invoke(object, stream_count, cells, cells + 4)); failed(hr)) return hr;
        const auto counts = x.memory.read<std::array<Dword, 2>>(cells);
        const auto name = [](const char16_t* text, Dword i) {
            const auto digits = std::to_string(i);
            return text + std::u16string(digits.begin(), digits.end());
        };
        constexpr Dword most = 64;
        for (Dword i = 0; i < std::min(counts[0], most); ++i) in.push_back(add_pin<ObjectInput>(x, i, name(u"in", i)));
        for (Dword i = 0; i < std::min(counts[1], most); ++i) out.push_back(add_pin<ObjectOutput>(x, i, name(u"out", i)));
        return s_ok;
    }
    Va Init(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        return init(x, {x.id(1), x.id(2)});
    }

    // ---- Types ----

    Dword set_type(Context& x, unsigned slot, Dword index, const Format* f, Dword flags) {
        if (!object) return e_fail;
        if (!f) return Dword(x.invoke(object, slot, index, 0, flags));
        Scratch type(x, Format::bytes);
        f->write(x, type);
        const auto hr = Dword(x.invoke(object, slot, index, type, flags));
        free_format(x, type, false);
        return hr;
    }
    std::vector<Format> types(Context& x, unsigned slot, Dword index) {
        std::vector<Format> list;
        Scratch type(x, Format::bytes);
        while (object && list.size() < 1000) {
            x.memory.write(type, std::array<Byte, Format::bytes>{});
            if (Dword(x.invoke(object, slot, index, list.size(), type)) != s_ok) break;
            list.push_back(Format::read(x.memory, type));
            free_format(x, type, false);
        }
        return list;
    }

    // ---- States ----

    Dword usable(Context&) override { return object ? s_ok : e_fail; }
    Dword pausing(Context& x, State from) override {
        if (from != State::stopped) return s_ok;
        const auto hr = Dword(x.invoke(object, allocate));
        if (failed(hr)) return Stop(x), hr;
        allocated = true;
        return s_ok;
    }
    void stopping(Context& x) override {
        while (busy) x.sleep(1); // the buffers are gone, so whoever is inside will soon be out
        if (!std::exchange(allocated, false)) return;
        x.invoke(object, object_flush);
        x.invoke(object, release_all);
    }

    // ---- Samples ----

    struct Inside {
        Wrapper& w;
        std::shared_ptr<Object> keep;
        explicit Inside(Wrapper& f) : w(f), keep(f.shared_from_this()) { ++w.busy; }
        ~Inside() { --w.busy; }
    };
    struct Empty { std::shared_ptr<ObjectOutput> pin; Ptr sample, buffer; };

    // An empty sample for each output that is connected.
    Dword empty(Context& x, std::vector<Empty>& list) {
        list.clear();
        for (const auto& pin : out) {
            if (!pin->connected()) continue;
            Empty e{pin, {}, {}};
            if (const auto hr = pin->get_buffer(x, e.sample); failed(hr)) return hr;
            // The consumer may ask for another format.
            Scratch cell(x, 8);
            x.memory.write(cell, Va{});
            if (Dword(x.invoke(e.sample.get(), 13, cell)) == s_ok)
                if (const auto type = x.memory.read<Va>(cell)) {
                    const auto f = Format::read(x.memory, type);
                    free_format(x, type, true);
                    if (const auto hr = set_type(x, set_output, pin->index, &f, 0); failed(hr)) return hr;
                    pin->format = f;
                }
            e.buffer = buffer_of(x, e.sample.get(), 0);
            list.push_back(std::move(e));
        }
        return s_ok;
    }
    // Takes out all there is, beginning with samples that are already there.
    // Returns why a consumer does not want more. Errors of the object end it.
    Dword produce(Context& x, std::vector<Empty>& list) {
        if (out.empty()) return s_ok;
        Scratch cells(x, 16 + sizeof(OutputData) * out.size());
        const auto table = cells + 16;
        for (bool more = true; more;) {
            more = false;
            std::vector<OutputData> data(out.size());
            for (const auto& e : list) data[e.pin->index].buffer = e.buffer.get();
            for (std::size_t i = 0; i < data.size(); ++i) x.memory.write(table + sizeof(OutputData) * i, data[i]);
            const auto hr = Dword(x.invoke(object, process_output, discard_without_buffer, data.size(), table, cells));
            if (failed(hr)) break;
            for (std::size_t i = 0; i < data.size(); ++i) data[i] = x.memory.read<OutputData>(table + sizeof(OutputData) * i);
            for (auto& e : list) {
                const auto& d = data[e.pin->index];
                more |= bool(d.status & data_more);
                const auto length = x.core.as<SampleBuffer>(e.buffer.get())->length;
                if (!length) continue;
                x.invoke(e.sample.get(), 12, length);
                SampleInfo info;
                info.sync = d.status & data_sync;
                if (d.status & data_time) {
                    info.start = d.start;
                    if (d.status & data_length) info.stop = d.start + d.length;
                }
                describe_sample(x, e.sample.get(), info);
                e.buffer.reset();
                if (const auto result = e.pin->deliver(x, e.sample.get()); result != s_ok) return result;
            }
            if (more) if (const auto result = empty(x, list); failed(result)) return result;
        }
        return s_ok;
    }
    Dword receive(Context& x, ObjectInput& pin, Va sample, const SampleInfo& info) {
        const Inside inside(*this);
        std::vector<Empty> list;
        if (info.gap) {
            // What came before the gap goes out first.
            if (const auto hr = Dword(x.invoke(object, object_gap, pin.index)); failed(hr)) return hr;
            if (const auto hr = empty(x, list); failed(hr)) return hr;
            if (const auto hr = produce(x, list); hr != s_ok) return hr;
        }
        if (const auto hr = empty(x, list); failed(hr)) return hr;
        Dword flags = info.sync ? data_sync : 0;
        Time start{}, length{};
        if (info.start) {
            flags |= data_time | data_length;
            start = *info.start, length = info.stop.value_or(start + 1) - start;
        }
        const auto buffer = buffer_of(x, sample, info.size);
        if (const auto hr = Dword(x.invoke(object, process_input, pin.index, buffer.get(), flags, Va(start), Va(length))); failed(hr)) return hr;
        return produce(x, list);
    }
    void end(Context& x, ObjectInput& pin) {
        const Inside inside(*this);
        x.invoke(object, object_gap, pin.index);
        // With several inputs the others go on.
        if (std::ranges::any_of(in, [](const auto& i) { return i->connected() && !i->ended; })) return;
        std::vector<Empty> list;
        if (!failed(empty(x, list))) produce(x, list);
        list.clear();
        x.invoke(object, object_flush);
        for (const auto& o : out) o->deliver_end(x);
    }

    // ---- IPersistStream: which object it is, then what that one keeps ----

    template<class F> Dword with_inner_stream(Context& x, F&& call) {
        if (!inner) return s_ok;
        const auto p = x.query(inner.get(), iid_persist_stream);
        return p ? Dword(call(p.get())) : Dword(s_ok);
    }
    Va IsDirty(Context&) { return s_false; }
    Va LoadStream(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto stream = x.arg(1);
        Scratch cells(x, 40);
        const auto hr = Dword(x.invoke(stream, 3, cells, 32, cells + 32));
        if (failed(hr)) return hr;
        if (x.memory.read<Dword>(cells + 32) != 32) return e_fail;
        if (const auto made = init(x, x.memory.read<std::array<Guid, 2>>(cells)); failed(made)) return made;
        return with_inner_stream(x, [&](Va p) { return x.invoke(p, 5, stream); });
    }
    Va SaveStream(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!inner) return e_unexpected;
        const auto stream = x.arg(1), clear = x.arg(2);
        Scratch cells(x, 40);
        x.memory.write(cells, identity);
        if (const auto hr = Dword(x.invoke(stream, 4, cells, 32, 0)); failed(hr)) return hr;
        return with_inner_stream(x, [&](Va p) { return x.invoke(p, 6, stream, clear); });
    }
    Va GetSizeMax(Context& x) {
        const auto out_size = x.arg(1);
        if (!out_size) return e_pointer;
        x.memory.write(out_size, std::uint64_t{});
        const auto hr = with_inner_stream(x, [&](Va p) { return x.invoke(p, 7, out_size); });
        if (!failed(hr)) x.memory.write(out_size, x.memory.read<std::uint64_t>(out_size) + 32);
        return hr;
    }
};

Wrapper& ObjectInput::wrapper() const { return static_cast<Wrapper&>(filter()); }
Wrapper& ObjectOutput::wrapper() const { return static_cast<Wrapper&>(filter()); }

Dword ObjectInput::accept(Context& x, const Format& f) { return wrapper().set_type(x, set_input, index, &f, test_only) == s_ok ? s_ok : s_false; }
std::vector<Format> ObjectInput::formats(Context& x) { return wrapper().types(x, input_type_at, index); }
Dword ObjectInput::joined(Context& x) { return wrapper().set_type(x, set_input, index, &format, 0); }
void ObjectInput::parted(Context& x) {
    wrapper().set_type(x, set_input, index, nullptr, clear_type);
    InputPin::parted(x);
}
Dword ObjectInput::receive(Context& x, Va sample, SampleInfo& info) { return ended ? e_rejected_at_end : wrapper().receive(x, *this, sample, info); }
Dword ObjectInput::end_of_stream(Context& x) { return wrapper().end(x, *this), s_ok; }
void ObjectInput::begin_flush(Context& x) {
    const auto all = wrapper().out;
    for (const auto& o : all) o->deliver_begin_flush(x);
}
void ObjectInput::end_flush(Context& x) {
    auto& w = wrapper();
    while (w.busy) x.sleep(1);
    x.invoke(w.object, object_flush);
    const auto all = w.out;
    for (const auto& o : all) o->deliver_end_flush(x);
}
void ObjectInput::new_segment(Context& x) {
    const auto all = wrapper().out;
    const auto s = segment;
    for (const auto& o : all) o->deliver_segment(x, s);
}
Va ObjectInput::GetAllocatorRequirements(Context& x) {
    const auto to = x.arg(1);
    if (!to) return e_pointer;
    Scratch cells(x, 16);
    const auto hr = Dword(x.invoke(wrapper().object, input_size, index, cells, cells + 4, cells + 8));
    if (failed(hr)) return hr;
    x.memory.write(to, std::array<Dword, 3>{1, x.memory.read<Dword>(cells), x.memory.read<Dword>(cells + 8)}); // nothing about a prefix
    return s_ok;
}

Va ObjectOutput::passing_pin() { return wrapper().in.empty() ? 0 : wrapper().in[0]->Object::pointer(pin_type); }
Dword ObjectOutput::accept(Context& x, const Format& f) { return wrapper().set_type(x, set_output, index, &f, test_only) == s_ok ? s_ok : s_false; }
std::vector<Format> ObjectOutput::formats(Context& x) { return wrapper().types(x, output_type_at, index); }
Dword ObjectOutput::agree(Context& x) {
    auto& w = wrapper();
    if (const auto hr = w.set_type(x, set_output, index, &format, 0); failed(hr)) return hr;
    Scratch cells(x, 8);
    if (const auto hr = Dword(x.invoke(w.object, output_size, index, cells, cells + 4)); failed(hr)) return hr;
    needs = {1, x.memory.read<Long>(cells), x.memory.read<Long>(cells + 4), 0};
    return OutputPin::agree(x);
}
void ObjectOutput::buffers(Properties& p) {
    p.count = std::max(p.count, needs.count);
    p.size = std::max({p.size, needs.size, Long(16384)});
    p.align = std::max(p.align, needs.align);
}
void ObjectOutput::parted(Context& x) {
    wrapper().set_type(x, set_output, index, nullptr, clear_type);
    OutputPin::parted(x);
}

constexpr Method wrapper_methods[] = {MEDIA_METHOD(Wrapper, Init)};
constexpr Interface wrapper_type{"IDMOWrapperFilter", iid_dmo_wrapper, nullptr, wrapper_methods};
constexpr Method persist_stream_methods[] = {{"GetClassID", bound<Filter, &Filter::GetClassID>}, MEDIA_METHOD(Wrapper, IsDirty), {"Load", bound<Wrapper, &Wrapper::LoadStream>},
                                             {"Save", bound<Wrapper, &Wrapper::SaveStream>}, MEDIA_METHOD(Wrapper, GetSizeMax)};
constexpr Interface persist_stream_type{"WrapperPersistStream", iid_persist_stream, nullptr, persist_stream_methods};

} // namespace

std::span<const Class> ds_dmo_classes() {
    // Programs may create it as part of another object, but then it is not.
    static constexpr Class classes[] = {{class_dmo_wrapper, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<Wrapper>(); }, true, true}};
    return classes;
}

} // namespace transmute::win64::media::ds
