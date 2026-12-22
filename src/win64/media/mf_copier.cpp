#include "win64/media/mf_topology.hpp"
#include "win64/media/transform.hpp"

// The transform that copies samples into those of its caller, for sinks whose
// samples live in memory of their own.
namespace transmute::win64::media::mf {
namespace {

struct Copier : Transform {
    Dword size{}; // of the last type that had one
    Ptr waiting;
    std::vector<const Interface*> interfaces() const override { return {&transform_type}; }
    void setup(Context& x) {
        attributes = x.core.make<PlainAttributes>();
        attributes->items.set(mft_dynamic_change, 1);
    }

    static Items major(const Guid& id) {
        Items t;
        t.set(mt_major_type, Value::id(id));
        return t;
    }
    std::vector<Items> input_types() override {
        std::vector<Items> list;
        list.push_back(major(major_video));
        list.push_back(major(major_audio));
        return list;
    }
    std::vector<Items> output_types() override {
        std::vector<Items> list;
        if (in) list.push_back(in->copy(*current()));
        return list;
    }
    bool output_first() const override { return true; }
    Dword accept(const Items& type) {
        if (!type.id(mt_major_type)) return e_no_attribute;
        return s_ok;
    }
    Dword accept_input(Items& type) override { return accept(type); }
    Dword accept_output(Items& type) override { return accept(type); }
    static Dword bytes_of(const Items& type) {
        const auto subtype = type.id(mt_subtype);
        const auto [width, height] = halves(type.u64(mt_frame_size).value_or(0));
        const auto picture = subtype && width ? picture_size(*subtype, width, height) : std::nullopt;
        return picture ? *picture : type.u32(mt_sample_size, 0);
    }
    void input_changed() override {
        out.reset();
        waiting.reset();
        if (in) size = bytes_of(*in);
    }
    void output_changed() override {
        if (out) size = bytes_of(*out);
    }
    Dword input_info(StreamInfo& i) override {
        if (in) i.size = bytes_of(*in);
        return s_ok;
    }
    Dword output_info(StreamInfo& i) override {
        i.size = size;
        return s_ok;
    }

    bool accepting() override { return !waiting; }
    bool holding() override { return bool(waiting); }
    void flush() override { waiting.reset(); }
    Dword feed(Context& x, Va sample) override {
        waiting = Ptr::add(x, sample);
        return s_ok;
    }
    Dword process(Context& x, Va sample, Dword&) override {
        if (!waiting) return e_need_input;
        if (!sample) return e_invalid_arg;
        const auto from = std::exchange(waiting, {});
        std::vector<Byte> data;
        if (const auto hr = read_sample(x, from.get(), data); failed(hr)) return hr;
        const Scratch cell(x, 8);
        x.memory.write<Va>(cell, 0);
        if (const auto hr = Dword(x.invoke(sample, 40, 0, cell)); failed(hr)) return hr; // GetBufferByIndex
        const auto buffer = Ptr::take(x.memory.read<Va>(cell));
        if (const auto hr = write_buffer(x, buffer.get(), data); failed(hr)) return hr;
        store_items(x, sample, read_items(x, from.get()));
        if (!failed(Dword(x.invoke(from.get(), 33, cell)))) x.invoke(sample, 34, x.memory.read<Dword>(cell));
        if (const auto t = sample_time(x, from.get())) x.invoke(sample, 36, *t);
        if (const auto t = sample_length(x, from.get())) x.invoke(sample, 38, *t);
        return s_ok;
    }
    Dword manager(Context&, Va) override { return s_ok; }
};

} // namespace

Dword create_copier(Context& x, Ptr& out) {
    const auto copier = make_transform<Copier>(x);
    out = Ptr::take(copier->pointer(transform_type));
    return s_ok;
}

} // namespace transmute::win64::media::mf
