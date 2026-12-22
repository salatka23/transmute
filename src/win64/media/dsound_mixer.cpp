#include "win64/media/dsound.hpp"

#include <algorithm>
#include <cmath>

namespace transmute::win64::media::dsound {
namespace {

constexpr std::uint64_t one_frame = std::uint64_t{1} << 32;
constexpr Dword at_end = 0xffffffff;

double dot(const Vector& a, const Vector& b) { return double(a.x) * b.x + double(a.y) * b.y + double(a.z) * b.z; }
Vector minus(const Vector& a, const Vector& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
double length(const Vector& a) { return std::sqrt(dot(a, a)); }
Vector cross(const Vector& a, const Vector& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

// What a voice adds to a stretch of output, taken from it in one step so
// that the program may change the voice while its effects run.
struct Part {
    std::shared_ptr<Voice> voice;
    unsigned moves{};
    std::vector<Byte> raw;    // frames not read before
    std::vector<Frame> ahead; // those read before, and then those of `raw`
    std::uint64_t first{}, position{}, step{};
    std::uint32_t frames{}; // of the output
    double left{}, right{};
};

Part take(const Device& device, const std::shared_ptr<Voice>& shared, std::uint32_t frames) {
    auto& v = *shared;
    Part p{shared, v.moves, {}, std::move(v.ahead), v.first, v.passed};
    const auto heard = v.source ? hear(*v.source, device.listener, v.mute_far) : Heard{};
    const auto speed = std::min(v.frequency * heard.speed, 200000.0) / device.rate;
    p.step = std::max<std::uint64_t>(1, std::uint64_t(std::llround(speed * double(one_frame))));
    p.left = heard.left * loudness(v.volume) * loudness(device.volume) * loudness(std::min(0, -v.pan)) * loudness(std::min(0, -device.pan));
    p.right = heard.right * loudness(v.volume) * loudness(device.volume) * loudness(std::min(0, v.pan)) * loudness(std::min(0, device.pan));
    p.frames = frames;
    const auto end = v.looping ? UINT64_MAX : std::uint64_t{v.length()} - v.start;
    if (!v.looping) {
        const auto left = (end << 32) - std::min(end << 32, v.passed);
        p.frames = std::uint32_t(std::min<std::uint64_t>(frames, (left + p.step - 1) / p.step));
    }
    v.passed += frames * p.step;
    if (v.silent) return p;
    // One frame more than is played, to interpolate with.
    const auto from = v.first + p.ahead.size(), to = std::min(end, (v.passed >> 32) + 2);
    const auto size = v.length();
    for (auto at = from; at < to;) {
        const auto frame = std::uint32_t((v.start + at) % size);
        const auto run = std::min<std::uint64_t>(to - at, size - frame);
        const auto old = p.raw.size();
        p.raw.resize(old + run * v.format.align);
        v.samples->memory.read(v.samples->address + std::uint64_t{frame} * v.format.align, p.raw.data() + old, run * v.format.align);
        at += run;
    }
    return p;
}

void run_effects(Context& x, Part& p) {
    std::vector<Ptr> effects;
    for (const auto& e : p.voice->effects) effects.push_back(Ptr::add(x, e.in_place.get()));
    const Scratch data(x, p.raw.size());
    x.memory.write(data, p.raw.data(), p.raw.size());
    constexpr unsigned process = 3;
    for (const auto& e : effects) x.invoke(e.get(), process, p.raw.size(), data, 0, 0);
    x.memory.read(data, p.raw.data(), p.raw.size());
}

void add(const Part& p, std::vector<std::array<double, 2>>& mix) {
    if (!p.left && !p.right) return;
    auto at = p.position;
    for (std::uint32_t i = 0; i < p.frames; ++i, at += p.step) {
        const auto index = (at >> 32) - p.first;
        if (index >= p.ahead.size()) break;
        const auto a = p.ahead[index], b = index + 1 < p.ahead.size() ? p.ahead[index + 1] : a;
        const auto part = double(at & (one_frame - 1)) / double(one_frame);
        mix[i][0] += p.left * (a.left + part * (b.left - a.left));
        mix[i][1] += p.right * (a.right + part * (b.right - a.right));
    }
}

// The events of the positions between two moments, in their order.
void passed(const Voice& v, std::uint64_t before, std::vector<Va>& events) {
    const auto size = v.length();
    auto from = before >> 32, to = v.passed >> 32;
    if (!v.looping) to = std::min<std::uint64_t>(to, size - v.start);
    std::vector<std::pair<std::uint64_t, Va>> found;
    for (const auto& n : v.notices) {
        if (n.offset == at_end) continue;
        const auto now = (v.start + from) % size, wanted = std::uint64_t{n.offset / v.format.align};
        const auto away = (wanted + size - now) % size;
        if (from + away < to) found.emplace_back(away, n.event);
    }
    std::ranges::stable_sort(found, {}, &std::pair<std::uint64_t, Va>::first);
    for (const auto& f : found) events.push_back(f.second);
}

// Milliseconds until something in the program may wait for happens.
Dword next_moment(const Device& device) {
    double wait = 0.01;
    for (const auto& v : device.playing) {
        const auto rate = double(std::max<Dword>(1, v->frequency));
        const auto size = v->length();
        if (!v->looping) wait = std::min(wait, (size - v->start - double(v->passed) / double(one_frame)) / rate);
        for (const auto& n : v->notices)
            if (n.offset != at_end) wait = std::min(wait, ((n.offset / v->format.align + size - v->frame()) % size + 1) / rate);
    }
    return Dword(std::clamp(std::ceil(wait * 1000), 1.0, 10.0));
}

struct Mixer : State {
    std::vector<std::weak_ptr<Device>> devices;
    bool running{};

    void run(Context& x) {
        // Lingers for a while, as programs start one sound after another.
        for (unsigned idle = 0; idle < 100;) {
            Dword wait = 10;
            bool any{};
            std::erase_if(devices, [](const auto& d) { return d.expired(); });
            for (const auto& weak : std::vector(devices)) {
                const auto device = weak.lock();
                if (!device || device->playing.empty()) continue;
                any = true;
                advance(x, device);
                wait = std::min(wait, next_moment(*device));
            }
            idle = any ? 0 : idle + 1;
            x.settle();
            x.sleep(wait);
        }
        running = false;
    }
};

} // namespace

double loudness(Long hundredths) { return hundredths <= -10000 ? 0 : std::pow(10.0, hundredths / 2000.0); }

Heard hear(const Source3d& s, const Listener& l, bool mute_far) {
    if (s.mode == 2) return {};
    const bool relative = s.mode == 1;
    const auto way = relative ? s.position : minus(s.position, l.position);
    const auto distance = length(way);
    Heard h;
    if (!(distance > 0)) return h; // at the listener, or not a place
    // Volume by distance, and by where the source points.
    const auto nearest = std::max(1e-6, double(s.nearest)), farthest = std::max(nearest, double(s.farthest));
    double gain = distance > farthest && mute_far ? 0 : 1;
    if (const auto d = std::clamp(distance, nearest, farthest); d > nearest) gain *= nearest / (nearest + l.rolloff * (d - nearest));
    if (const auto cone = length(s.cone); s.outside < 360 && cone > 0) {
        const auto angle = 2 * std::acos(std::clamp(-dot(s.cone, way) / (cone * distance), -1.0, 1.0)) * 180 / 3.14159265358979323846;
        const auto between = angle <= s.inside ? 0 : angle >= s.outside ? 1 : (angle - s.inside) / (s.outside - s.inside);
        gain *= loudness(Long(s.outside_volume * between));
    }
    const auto side = (relative ? way.x : dot(way, cross(l.top, l.front))) / distance;
    h.left = gain * std::sqrt(std::clamp(1 - side, 0.1, 1.0));
    h.right = gain * std::sqrt(std::clamp(1 + side, 0.1, 1.0));
    // The Doppler effect. Sound travels 360 metres in a second here, and
    // nothing gets closer or away at more than half that speed.
    const auto closing = (-dot(s.velocity, way) + (relative ? 0 : dot(l.velocity, way))) / distance * l.distance * l.doppler;
    if (std::isfinite(closing)) h.speed = 360 / (360 - std::clamp(closing, -180.0, 180.0));
    return h;
}

Samples::Samples(Context& x, Dword bytes) : vm(x.core.vm), memory(x.memory), address(vm.allocate(bytes, true)), size(bytes) {
    if (!address) throw std::bad_alloc();
}
void Samples::silence(Byte value) {
    const std::vector<Byte> data(size, value);
    memory.write(address, data.data(), size);
}

void signal_end(Context& x, const Voice& v) {
    std::vector<Va> events;
    for (const auto& n : v.notices)
        if (n.offset == at_end) events.push_back(n.event);
    for (const auto e : events) x.set_event(e);
}

void advance(Context& x, const std::shared_ptr<Device>& device) {
    auto& d = *device;
    if (d.busy || d.playing.empty()) return;
    // Up to now and no further, or a slow machine would never get out of here.
    auto due = std::uint64_t(std::max(0.0, (now_seconds() - d.origin) * d.rate));
    // After a long stop of the whole process sound goes on where it was.
    if (const auto most = d.done + 4 * std::uint64_t{d.rate}; due > most) d.origin += double(due - most) / d.rate, due = most;
    const auto origin = d.origin;
    while (!d.busy && !d.playing.empty() && d.origin == origin && d.done < due) {
        const auto frames = std::uint32_t(std::min<std::uint64_t>(due - d.done, d.rate / 4 + 1));
        d.done += frames;

        std::vector<Part> parts;
        std::vector<Va> events;
        std::vector<std::shared_ptr<Voice>> ended;
        std::uint32_t heard{};
        bool effects{};
        for (const auto& v : d.playing) {
            const auto before = v->passed;
            parts.push_back(take(d, v, frames));
            if (!v->silent) heard = std::max(heard, parts.back().frames);
            effects |= !v->effects.empty() && !parts.back().raw.empty();
            passed(*v, before, events);
            if (!v->looping && v->passed >> 32 >= v->length() - v->start) ended.push_back(v);
        }
        for (const auto& v : ended) {
            stop(d, *v);
            v->move(0);
            for (const auto& n : v->notices)
                if (n.offset == at_end) events.push_back(n.event);
        }
        if (effects) {
            d.busy = true;
            for (auto& p : parts)
                if (!p.voice->effects.empty() && !p.raw.empty()) run_effects(x, p);
            d.busy = false;
        }
        std::vector<std::array<double, 2>> mix(heard);
        for (auto& p : parts) {
            auto& v = *p.voice;
            if (v.silent) continue;
            const auto fresh = render(v.format, p.raw);
            p.ahead.insert(p.ahead.end(), fresh.begin(), fresh.end());
            add(p, mix);
            if (v.moves != p.moves) continue; // the program moved it, or it ended
            const auto used = std::min<std::uint64_t>(p.ahead.size(), (v.passed >> 32) - p.first);
            v.ahead.assign(p.ahead.begin() + std::ptrdiff_t(used), p.ahead.end());
            v.first = p.first + used;
        }
        std::vector<Frame> out(heard);
        const auto round = [](double value) { return std::int16_t(std::lrint(std::clamp(value, -32768.0, 32767.0))); };
        std::ranges::transform(mix, out.begin(), [&](const auto& m) { return Frame{round(m[0]), round(m[1])}; });
        x.core.state<AudioOutput>().play(out);
        for (const auto e : events) x.set_event(e);
    }
}

void play(Context& x, const std::shared_ptr<Device>& device, const std::shared_ptr<Voice>& voice) {
    advance(x, device);
    if (std::ranges::find(device->playing, voice) == device->playing.end()) {
        if (device->playing.empty()) device->origin = now_seconds(), device->done = 0;
        device->playing.push_back(voice);
    }
    voice->playing = true;
    auto& mixer = x.core.state<Mixer>();
    if (std::ranges::none_of(mixer.devices, [&](const auto& d) { return d.lock() == device; })) mixer.devices.push_back(device);
    if (mixer.running) return;
    mixer.running = true;
    const auto thread = x.spawn([](Context& own) { own.core.state<Mixer>().run(own); });
    if (!thread) mixer.running = false;
    x.close(thread);
}

void stop(Device& device, Voice& voice) {
    voice.playing = false;
    std::erase_if(device.playing, [&](const auto& v) { return v.get() == &voice; });
}

} // namespace transmute::win64::media::dsound
