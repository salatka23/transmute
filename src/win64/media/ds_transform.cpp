#include "win64/media/ds_transform.hpp"

namespace transmute::win64::media::ds {

Transform& TransformInput::transform() const { return static_cast<Transform&>(filter()); }
Transform& TransformOutput::transform() const { return static_cast<Transform&>(filter()); }

namespace {
struct Inside {
    Transform& t;
    std::shared_ptr<Object> keep;
    explicit Inside(Transform& f) : t(f), keep(f.shared_from_this()) { ++t.busy; }
    ~Inside() { --t.busy; }
};
} // namespace

Dword TransformInput::accept(Context& x, const Format& f) { return transform().takes(x, f); }
Dword TransformInput::joined(Context& x) { return transform().taken(x), s_ok; }
Dword TransformInput::receive(Context& x, Va, SampleInfo& info) {
    auto& t = transform();
    if (!t.out->connected()) return e_not_connected;
    if (!t.begun) return e_wrong_state;
    const Inside inside(t);
    return t.receive(x, info);
}
void TransformInput::format_changed(Context& x) {
    auto& t = transform();
    if (!t.begun) return;
    const Inside inside(t);
    t.end(x);
    t.taken(x);
    t.begun = !failed(t.begin(x));
}
Dword TransformInput::end_of_stream(Context& x) {
    auto& t = transform();
    const Inside inside(t);
    if (t.begun) t.drain(x);
    t.out->deliver_end(x);
    return s_ok;
}
void TransformInput::begin_flush(Context& x) { transform().out->deliver_begin_flush(x); }
void TransformInput::end_flush(Context& x) {
    transform().flush();
    transform().out->deliver_end_flush(x);
}
void TransformInput::new_segment(Context& x) { transform().out->deliver_segment(x, segment); }

Va TransformOutput::passing_pin() { return transform().in->Object::pointer(pin_type); }
Va TransformOutput::QualityNotify(Context& x) {
    auto& t = transform();
    if (!t.passes_quality()) return s_ok;
    const auto self = t.Object::pointer(filter_type);
    if (t.in->quality) return Dword(x.invoke(t.in->quality, 3, self, x.arg(2)));
    if (t.in->peer) if (const auto to = x.query(t.in->peer.get(), iid_quality)) return Dword(x.invoke(to.get(), 3, self, x.arg(2)));
    return e_not_found;
}
std::vector<Format> TransformOutput::formats(Context& x) {
    if (!transform().in->connected()) return {};
    return transform().proposals(x);
}
Dword TransformOutput::accept(Context& x, const Format& f) { return transform().in->connected() ? transform().makes(x, f) : Dword(s_false); }
Dword TransformOutput::query_accept(Context& x, const Format& f) { return transform().in->connected() ? transform().claims(x, f) : Dword(s_false); }
void TransformOutput::buffers(Properties& wanted) { transform().buffers(wanted); }

void Transform::setup(Context& x) {
    const auto [first, second] = pin_names();
    in = add_pin<TransformInput>(x, first);
    out = add_pin<TransformOutput>(x, second);
}

Dword Transform::pausing(Context& x, State from) {
    if (from != State::stopped || begun || !in->connected() || !out->connected()) return s_ok;
    if (const auto hr = begin(x); failed(hr)) {
        Stop(x);
        return hr;
    }
    begun = true;
    return s_ok;
}
void Transform::stopping(Context& x) {
    // Its buffers are gone, so whoever is inside will soon be out.
    while (busy) x.sleep(1);
    if (std::exchange(begun, false)) end(x);
    flush();
}

Dword Transform::fresh(Context& x, Ptr& sample, Va& data, Dword& room) {
    if (const auto hr = out->get_buffer(x, sample); failed(hr)) return hr;
    Scratch cell(x, 8);
    x.memory.write(cell, Va{});
    if (Dword(x.invoke(sample.get(), 13, cell)) == s_ok)
        if (const auto type = x.memory.read<Va>(cell)) {
            const auto f = Format::read(x.memory, type);
            free_format(x, type, true);
            if (const auto hr = change(x, f); failed(hr)) return hr;
        }
    if (const auto hr = Dword(x.invoke(sample.get(), 3, cell)); failed(hr)) return hr;
    data = x.memory.read<Va>(cell);
    room = Dword(x.invoke(sample.get(), 4));
    return s_ok;
}

void Gathered::add(std::span<const Byte> more, std::optional<Time> time) {
    if (time) times.emplace_back(data.size(), *time);
    data.insert(data.end(), more.begin(), more.end());
}
std::optional<Time> Gathered::take_time(std::size_t at) {
    std::optional<Time> found;
    while (!times.empty() && times.front().first <= at) found = times.front().second, times.pop_front();
    return found;
}
void Gathered::drop(std::size_t bytes) {
    data.erase(data.begin(), data.begin() + std::ptrdiff_t(bytes));
    for (auto& t : times) t.first -= std::min(t.first, bytes);
}

} // namespace transmute::win64::media::ds
