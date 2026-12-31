#include "win64/media/midi_synth.hpp"

#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <cmath>

#include "win64/media/audio_toolbox.hpp"

namespace transmute::win64::media {
namespace {

// The DLS synthesizer of macOS with its General MIDI instruments. It is
// asked for samples; nothing connects it to a device.
AudioComponent component() {
    AudioComponentDescription d{};
    d.componentType = kAudioUnitType_MusicDevice;
    d.componentSubType = kAudioUnitSubType_DLSSynth;
    d.componentManufacturer = kAudioUnitManufacturer_Apple;
    static const auto found = AudioComponentFindNext(nullptr, &d);
    return found;
}

class HostSynth : public Synth {
    static constexpr UInt32 most = 4096;
    AudioUnit unit_{};
    Float64 at_{};
    std::vector<float> sides_[2];
public:
    ~HostSynth() override {
        if (!unit_) return;
        AudioUnitUninitialize(unit_);
        AudioComponentInstanceDispose(unit_);
    }
    bool open() {
        if (!component() || AudioComponentInstanceNew(component(), &unit_)) return false;
        AudioStreamBasicDescription f{};
        f.mSampleRate = rate;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = UInt32(kAudioFormatFlagsNativeFloatPacked) | UInt32(kAudioFormatFlagIsNonInterleaved);
        f.mBytesPerPacket = f.mBytesPerFrame = 4;
        f.mFramesPerPacket = 1;
        f.mChannelsPerFrame = 2;
        f.mBitsPerChannel = 32;
        const UInt32 frames = most, offline = 1;
        if (AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &f, sizeof(f)) ||
            AudioUnitSetProperty(unit_, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &frames, sizeof(frames))) return false;
        AudioUnitSetProperty(unit_, kAudioUnitProperty_OfflineRender, kAudioUnitScope_Global, 0, &offline, sizeof(offline));
        for (auto& s : sides_) s.resize(most);
        return !AudioUnitInitialize(unit_);
    }
    void send(std::span<const Byte> m) override {
        if (m.empty()) return;
        if (m[0] == 0xf0) MusicDeviceSysEx(unit_, m.data(), UInt32(m.size()));
        else if (m[0] < 0xf0) MusicDeviceMIDIEvent(unit_, m[0], m.size() > 1 ? m[1] : 0, m.size() > 2 ? m[2] : 0, 0);
    }
    void render(std::span<Frame> out) override {
        while (!out.empty()) {
            const auto n = UInt32(std::min<std::size_t>(out.size(), most));
            struct { UInt32 count; AudioBuffer sides[2]; } list{2, {{1, n * 4, sides_[0].data()}, {1, n * 4, sides_[1].data()}}};
            AudioUnitRenderActionFlags flags = 0;
            AudioTimeStamp time{};
            time.mSampleTime = at_;
            time.mFlags = kAudioTimeStampSampleTimeValid;
            const bool ok = !AudioUnitRender(unit_, &flags, &time, 0, n, reinterpret_cast<AudioBufferList*>(&list));
            const auto sample = [&](int side, UInt32 i) {
                return ok ? std::int16_t(std::lround(std::clamp(static_cast<float*>(list.sides[side].mData)[i], -1.f, 1.f) * 32767)) : std::int16_t{};
            };
            for (UInt32 i = 0; i < n; ++i) out[i] = {sample(0, i), sample(1, i)};
            at_ += n;
            out = out.subspan(n);
        }
    }
};

bool begins(std::span<const Byte> m, std::initializer_list<int> pattern) { // -1 matches any byte
    return m.size() >= pattern.size() && std::equal(pattern.begin(), pattern.end(), m.begin(), [](int p, Byte b) { return p < 0 || p == b; });
}

} // namespace

bool Synth::available() { return component(); }
std::unique_ptr<Synth> Synth::open() {
    auto s = std::make_unique<HostSynth>();
    return s->open() ? std::move(s) : nullptr;
}

unsigned MidiParser::length(Byte status) {
    if (status < 0xc0 || (status >= 0xe0 && status < 0xf0) || status == 0xf2) return 3;
    if (status < 0xe0 || status == 0xf1 || status == 0xf3) return 2;
    return status == 0xf0 ? 0 : 1;
}

// ---- The voice ---------------------------------------------------------

void MidiVoice::send(std::span<const Byte> m) {
    if (m.empty() || failed_) return;
    if (!synth_ && !(synth_ = Synth::open())) {
        failed_ = true;
        return;
    }
    if (m[0] == 0xf0) {
        // The volume of the whole device: universal, and Roland GS.
        if (begins(m, {0xf0, 0x7f, -1, 4, 1}) && m.size() >= 8) master_ = (m[6] << 7 | m[5]) / 16383.0;
        else if (begins(m, {0xf0, 0x41, -1, 0x42, 0x12, 0x40, 0, 4}) && m.size() >= 9) master_ = m[8] / 127.0;
        // General MIDI on, GS reset and XG on start over.
        else if (begins(m, {0xf0, 0x7e, -1, 9}) || begins(m, {0xf0, 0x41, -1, 0x42, 0x12, 0x40, 0, 0x7f}) || begins(m, {0xf0, 0x43, -1, 0x4c, 0, 0, 0x7e})) {
            master_ = 1;
            reset();
            for (Byte channel = 0; channel < 16; ++channel) {
                synth_->send(std::array<Byte, 3>{Byte(0xb0 | channel), 0, 0});
                synth_->send(std::array<Byte, 2>{Byte(0xc0 | channel), 0});
            }
        }
    } else if ((m[0] & 0xf0) == 0x90) {
        awake_ = true;
        quiet_ = 0;
    }
    synth_->send(m);
}

void MidiVoice::reset() {
    if (!synth_) return;
    for (Byte channel = 0; channel < 16; ++channel)
        for (const Byte controller : {64, 121, 123, 120}) synth_->send(std::array<Byte, 3>{Byte(0xb0 | channel), controller, 0});
}

void MidiVoice::advance(AudioOutput& out, std::size_t frames, double left, double right) {
    std::array<Frame, 1024> pcm;
    while (frames && awake_) {
        const auto part = std::span(pcm).first(std::min(frames, pcm.size()));
        synth_->render(part);
        bool silent = true;
        for (auto& f : part) {
            silent &= !f.left && !f.right;
            f.left = std::int16_t(f.left * left * master_);
            f.right = std::int16_t(f.right * right * master_);
        }
        out.play(part);
        frames -= part.size();
        quiet_ = silent ? quiet_ + part.size() : 0;
        if (quiet_ > Synth::rate) awake_ = false;
    }
}

// ---- Files -------------------------------------------------------------

namespace {

struct Reader {
    std::span<const Byte> in;
    std::size_t at{};
    bool good{true};
    std::uint32_t big(unsigned bytes) {
        std::uint32_t v = 0;
        for (; bytes; --bytes) v = v << 8 | byte();
        return v;
    }
    Byte byte() {
        if (at < in.size()) return in[at++];
        good = false;
        return 0;
    }
    std::uint32_t variable() {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const auto b = byte();
            v = v << 7 | (b & 0x7f);
            if (!(b & 0x80)) return v;
        }
        good = false;
        return v;
    }
    std::span<const Byte> take(std::size_t n) {
        if (n > in.size() - at) {
            n = in.size() - at;
            good = false;
        }
        at += n;
        return in.subspan(at - n, n);
    }
};

} // namespace

std::optional<Score> Score::read(std::span<const Byte> file) {
    const auto is = [](std::span<const Byte> b, std::string_view name) { return b.size() >= 4 && !std::memcmp(b.data(), name.data(), 4); };
    if (is(file, "RIFF") && file.size() >= 12 && is(file.subspan(8), "RMID")) {
        std::size_t at = 12;
        while (at + 8 <= file.size() && !is(file.subspan(at), "data")) {
            Dword size;
            std::memcpy(&size, file.data() + at + 4, 4);
            at += 8 + std::size_t(size) + (size & 1);
        }
        if (at + 8 > file.size()) return {};
        file = file.subspan(at + 8);
    }
    Reader r{file};
    if (!is(file, "MThd")) return {};
    r.at = 4;
    const auto header = r.big(4);
    const auto kind = r.big(2), tracks = r.big(2), division = r.big(2);
    if (!r.good || header < 6 || kind > 2 || !division) return {};
    r.take(header - 6);
    Score s;
    double step = 0;
    if (division & 0x8000) {
        s.rate = 256 - (division >> 8);
        const auto parts = division & 0xff;
        if (!parts || (s.rate != 24 && s.rate != 25 && s.rate != 29 && s.rate != 30)) return {};
        step = 1 / ((s.rate == 29 ? 30 / 1.001 : s.rate) * parts);
    } else {
        s.quarter = division;
        step = .5 / division; // 120 to the minute
    }
    std::vector<std::pair<std::uint64_t, double>> changes;
    for (unsigned track = 0; track < tracks && r.good;) {
        const auto name = r.take(4);
        const auto size = r.big(4);
        if (!r.good) break;
        const auto body = r.take(size);
        r.good = true; // a last track that was cut short is played as far as it goes
        if (!is(name, "MTrk")) {
            if (r.at >= file.size()) break;
            continue;
        }
        ++track;
        Reader t{body};
        // The patterns of a type 2 file follow each other.
        std::uint64_t now = kind == 2 ? s.ticks : 0;
        Byte running = 0;
        std::vector<Byte> exclusive;
        while (t.at < body.size() && t.good) {
            now += t.variable();
            auto status = t.byte();
            if (!t.good) break;
            s.ticks = std::max(s.ticks, now);
            if (status == 0xff) {
                const auto type = t.byte();
                const auto data = t.take(t.variable());
                if (!t.good || type == 0x2f) break;
                if (type == 0x51 && data.size() >= 3 && s.quarter)
                    changes.emplace_back(now, (data[0] << 16 | data[1] << 8 | data[2]) / 1e6 / s.quarter);
                continue;
            }
            if (status == 0xf0 || status == 0xf7) {
                const auto data = t.take(t.variable());
                if (status == 0xf0) exclusive.assign(1, 0xf0);
                exclusive.insert(exclusive.end(), data.begin(), data.end());
                if (!data.empty() && data.back() == 0xf7) s.events.push_back({now, std::exchange(exclusive, {})});
                running = 0;
                continue;
            }
            Event e{now, {}};
            if (status & 0x80) {
                if (status > 0xf0) break; // has no place in a file
                running = status;
                e.message = {status};
            } else {
                if (!running) break;
                e.message = {running, status};
            }
            while (e.message.size() < MidiParser::length(e.message[0])) e.message.push_back(t.byte() & 0x7f);
            if (t.good) s.events.push_back(std::move(e));
        }
    }
    std::ranges::stable_sort(s.events, {}, &Event::tick);
    std::ranges::stable_sort(changes, {}, &std::pair<std::uint64_t, double>::first);
    s.tempos.push_back({0, 0, step});
    for (const auto& [tick, next] : changes) {
        const auto at = s.seconds(tick);
        if (s.tempos.back().tick == tick) s.tempos.back().step = next;
        else s.tempos.push_back({tick, at, next});
    }
    return s;
}

double Score::seconds(std::uint64_t tick) const {
    auto it = std::ranges::upper_bound(tempos, tick, {}, &Tempo::tick);
    --it;
    return it->at + double(tick - it->tick) * it->step;
}
double Score::tick(double at) const {
    auto it = std::ranges::upper_bound(tempos, std::max(at, 0.0), {}, &Tempo::at);
    --it;
    return double(it->tick) + (it->step > 0 ? (at - it->at) / it->step : 0);
}

void ScorePlayer::play(AudioOutput& out, std::int64_t from, std::int64_t to, double left, double right) {
    const auto frame = [&](const Score::Event& e) { return std::llround(score_->seconds(e.tick) * Synth::rate); };
    if (from != at_) {
        // Everything but the notes before this place still holds.
        voice_.reset();
        for (next_ = 0; next_ < score_->events.size() && frame(score_->events[next_]) < from; ++next_)
            if (const auto kind = score_->events[next_].message[0] & 0xf0; kind != 0x90 && kind != 0x80) voice_.send(score_->events[next_].message);
        at_ = from;
    }
    for (; next_ < score_->events.size(); ++next_) {
        const auto due = std::max(frame(score_->events[next_]), at_);
        if (due >= to) break;
        voice_.advance(out, std::size_t(due - at_), left, right);
        at_ = due;
        voice_.send(score_->events[next_].message);
    }
    if (to > at_) voice_.advance(out, std::size_t(to - at_), left, right);
    at_ = to;
}

} // namespace transmute::win64::media
