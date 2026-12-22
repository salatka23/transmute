#include "win64/media/mp3_object.hpp"

#include <algorithm>

namespace transmute::win64::media {
namespace {

using ds::Format;
using mf::Time;
constexpr Dword no_stream = 0x80040201, not_accepted = 0x80040205, not_set = 0x80040203, not_accepting = 0x80040204, no_more = 0x80040206;
constexpr Guid iid_media_object = guid(0xd8ad0f58, 0x5494, 0x4102, {0x97, 0xc5, 0xec, 0x79, 0x8e, 0x59, 0xbc, 0xf4});
constexpr unsigned set_length = 3, max_length = 4, data_and_length = 5; // IMediaBuffer
enum : Dword { sync_point = 1, has_time = 2, has_length = 4, incomplete = 0x01000000 };
constexpr Dword largest_frame = 1152; // samples
constexpr Dword discard_without_buffer = 1;

// Formats without a tag are taken too.
std::optional<Wave> read_wave(const Format& f) {
    if (f.kind != ds::format_wave || f.block.size() < 16) return {};
    return Wave::parse(f.block);
}
Time time_of(Va frames, Dword rate) { return Time(frames * 10'000'000 / rate); }

} // namespace

// ---- Types -------------------------------------------------------------

Dword Mp3MediaObject::check_input(const Format& f) const {
    const auto w = read_wave(f);
    if (f.major != ds::major_audio || f.sub != ds::audio_mp3 || !w) return not_accepted;
    return w->rate && (w->channels == 1 || w->channels == 2) ? s_ok : not_accepted;
}
// Only the format counts, and only what this decoder can make of its input.
Dword Mp3MediaObject::check_output(const Format& f) const {
    const auto w = read_wave(f);
    if (!w) return not_accepted;
    if (w->rate != from_.rate && w->rate * 2 != from_.rate && w->rate * 4 != from_.rate) return not_accepted;
    if (w->bits != 8 && w->bits != 16 && w->bits != 32) return not_accepted;
    if (w->align != w->channels * w->bits / 8 || w->average != w->rate * w->align) return e_invalid_arg;
    return w->channels && w->channels <= from_.channels ? s_ok : not_accepted;
}
std::vector<Format> Mp3MediaObject::formats(bool output) const {
    std::vector<Format> list;
    if (!output) {
        Format f;
        f.major = ds::major_audio, f.sub = ds::audio_mp3;
        return {f};
    }
    for (auto channels = from_.channels; channels; --channels)
        for (const Word bits : {16, 8}) list.push_back(ds::sound_format(Wave::pcm(channels, from_.rate, bits)));
    return list;
}
Va Mp3MediaObject::listed(Context& x, bool output) const {
    if (x.u32(1)) return no_stream;
    if (output && !in_) return not_set;
    const auto list = formats(output);
    if (x.u32(2) >= list.size()) return no_more;
    const auto out = x.arg(3);
    if (!out) return s_ok;
    // What says how large samples are stays as the caller left it.
    auto f = list[x.u32(2)];
    const auto sizes = x.memory.read<std::array<Dword, 3>>(out + 32);
    f.fixed = sizes[0], f.temporal = sizes[1], f.sample_size = sizes[2];
    f.write(x, out);
    return s_ok;
}
Va Mp3MediaObject::set_type(Context& x, bool output) {
    enum : Dword { test_only = 1, clear = 2 };
    if (x.u32(1)) return no_stream;
    auto& slot = output ? out_ : in_;
    if (x.u32(3) & clear) {
        if (x.u32(3) & test_only) return e_invalid_arg;
        slot.reset();
        restart();
        return s_ok;
    }
    if (output && !in_) return not_set;
    if (!x.arg(2)) return e_pointer;
    auto f = Format::read(x.memory, x.arg(2));
    if (const auto hr = output ? check_output(f) : check_input(f)) return hr;
    if (x.u32(3) & test_only) return s_ok;
    if (output) {
        to_ = *read_wave(f);
        layout_ = {to_.tag == 3, to_.bits, to_.channels, to_.rate};
    } else {
        from_ = *read_wave(f);
        out_.reset();
    }
    slot = std::move(f);
    restart();
    return s_ok;
}
Va Mp3MediaObject::current(Context& x, bool output) const {
    const auto& type = output ? out_ : in_;
    if (x.u32(1)) return no_stream;
    if (!type) return not_set;
    if (!x.arg(2)) return e_pointer;
    type->write(x, x.arg(2));
    return s_ok;
}
Va Mp3MediaObject::GetInputType(Context& x) { return listed(x, false); }
Va Mp3MediaObject::GetOutputType(Context& x) { return listed(x, true); }
Va Mp3MediaObject::SetInputType(Context& x) { return set_type(x, false); }
Va Mp3MediaObject::SetOutputType(Context& x) { return set_type(x, true); }
Va Mp3MediaObject::GetInputCurrentType(Context& x) { return current(x, false); }
Va Mp3MediaObject::GetOutputCurrentType(Context& x) { return current(x, true); }

Va Mp3MediaObject::GetStreamCount(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    x.put(1, Dword(1));
    x.put(2, Dword(1));
    return s_ok;
}
Va Mp3MediaObject::GetInputStreamInfo(Context& x) { return x.u32(1) ? Va{no_stream} : x.put(2, Dword(0)) ? s_ok : e_pointer; }
Va Mp3MediaObject::GetOutputStreamInfo(Context& x) { return GetInputStreamInfo(x); }
Va Mp3MediaObject::GetInputSizeInfo(Context& x) {
    if (x.u32(1)) return no_stream;
    if (!in_ || !out_) return not_set;
    if (!x.arg(2) || !x.arg(4)) return e_pointer;
    x.put(2, Dword(0)); // any; there is no look-ahead to report either
    x.put(4, Dword(1));
    return s_ok;
}
Va Mp3MediaObject::GetOutputSizeInfo(Context& x) {
    if (x.u32(1)) return no_stream;
    if (!in_ || !out_) return not_set;
    if (!x.arg(2) || !x.arg(3)) return e_pointer;
    x.put(2, largest_frame * 2 * layout_.bits / 8); // as for two channels
    x.put(3, Dword(1));
    return s_ok;
}
Va Mp3MediaObject::GetInputMaxLatency(Context&) { return e_not_impl; }
Va Mp3MediaObject::SetInputMaxLatency(Context&) { return e_not_impl; }
Va Mp3MediaObject::AllocateStreamingResources(Context&) { return s_ok; }
Va Mp3MediaObject::FreeStreamingResources(Context&) { return s_ok; }
Va Mp3MediaObject::Lock(Context&) { return s_ok; } // calls are served one at a time

// ---- Data --------------------------------------------------------------

void Mp3MediaObject::restart() {
    buffer_.reset();
    data_.clear(), sound_.clear();
    decoder_.reset(), slower_.reset();
    base_ = 0, written_ = 0;
}
Va Mp3MediaObject::Flush(Context&) { return restart(), s_ok; }
Va Mp3MediaObject::Discontinuity(Context& x) {
    if (x.u32(1)) return no_stream;
    if (!in_ || !out_) return not_set;
    if (buffer_) return not_accepting;
    data_.clear(); // less than a frame
    if (slower_) slower_->finish(sound_);
    slower_.reset(), decoder_.reset();
    return s_ok;
}
Va Mp3MediaObject::GetInputStatus(Context& x) {
    if (x.u32(1)) return no_stream;
    if (!in_ || !out_) return not_set;
    return x.put(2, Dword(!buffer_)) ? s_ok : e_pointer;
}

std::optional<MpegAudioHeader> Mp3MediaObject::next_frame() {
    std::optional<MpegAudioHeader> found;
    std::size_t at = 0;
    for (; at + 4 <= data_.size(); ++at) {
        const auto rest = std::span<const Byte>(data_).subspan(at);
        const auto h = MpegAudioHeader::parse(rest);
        if (!h || h->layer != 3) continue;
        // Bytes that only look like a header are not followed by another.
        if (h->size + 4 <= rest.size() && !MpegAudioHeader::parse(rest.subspan(h->size))) continue;
        if (h->size <= rest.size()) found = h;
        break;
    }
    data_.erase(data_.begin(), data_.begin() + std::ptrdiff_t(at));
    return found;
}
void Mp3MediaObject::decode(const MpegAudioHeader& h) {
    if (!decoder_ || decoder_->rate() != h.rate || decoder_->channels() != h.channels) decoder_ = SoundDecoder::open(SoundFormat::mpeg3, h.rate, h.channels, {});
    std::vector<float> sound;
    if (decoder_) decoder_->decode(std::span<const Byte>(data_).first(h.size), sound);
    data_.erase(data_.begin(), data_.begin() + h.size);
    // Every frame gives all its samples: the host leaves out the delay at the
    // beginning, and a damaged frame is silent.
    const auto whole = std::size_t(h.samples) * h.channels;
    if (sound.size() < whole) sound.insert(sound.begin(), whole - sound.size(), 0.f);
    if (h.channels != layout_.channels) sound = mix_sound(sound, h.channels, layout_.channels, usual_mix(h.channels, layout_.channels));
    if (layout_.rate == from_.rate) {
        sound_.insert(sound_.end(), sound.begin(), sound.end());
        return;
    }
    if (!slower_) slower_ = std::make_unique<Resampler>(from_.rate, layout_.rate, layout_.channels);
    slower_->push(sound, sound_);
}

Va Mp3MediaObject::ProcessInput(Context& x) {
    if (x.u32(1)) return no_stream;
    if (!x.arg(2)) return e_pointer;
    if (!in_ || !out_) return not_set;
    if (buffer_) return not_accepting;
    const Scratch cells(x, 16);
    if (const auto hr = Dword(x.invoke(x.arg(2), data_and_length, cells, cells + 8)); failed(hr)) return hr;
    const auto bytes = read_array<Byte>(x.memory, x.memory.read<Va>(cells), x.memory.read<Dword>(cells + 8));
    if (x.u32(3) & has_time && data_.empty()) {
        base_ = Time(x.arg(4)) - time_of(sound_.size() / layout_.channels, layout_.rate);
        written_ = 0;
    }
    data_.insert(data_.end(), bytes.begin(), bytes.end());
    if (!next_frame()) return s_false; // more is needed
    buffer_ = Ptr::add(x, x.arg(2));
    return s_ok;
}
Va Mp3MediaObject::ProcessOutput(Context& x) {
    if (x.u32(2) != 1 || x.u32(1) & ~discard_without_buffer) return e_invalid_arg;
    if (!x.arg(3) || !x.arg(4)) return e_pointer;
    x.put(4, Dword(0));
    if (!in_ || !out_) return not_set;
    const auto record = x.arg(3), buffer = x.memory.read<Va>(record);
    const auto more = [&] { return buffer_ || !sound_.empty(); };
    if (!buffer) { // only asks whether there is something
        x.memory.write(record + 8, more() ? incomplete : 0u);
        return s_ok;
    }
    x.memory.write(record + 8, Dword(0));
    if (!more()) return s_false;
    const Scratch cells(x, 24);
    if (const auto hr = Dword(x.invoke(buffer, data_and_length, cells, cells + 8)); failed(hr)) return hr;
    if (const auto hr = Dword(x.invoke(buffer, max_length, cells + 16)); failed(hr)) return hr;
    const auto used = x.memory.read<Dword>(cells + 8), limit = x.memory.read<Dword>(cells + 16);
    const auto frame = layout_.frame();
    const auto room = std::size_t(limit > used ? limit - used : 0) / frame * layout_.channels; // in samples of a channel
    const auto step = from_.rate / layout_.rate;
    while (const auto h = next_frame()) {
        if (sound_.size() + std::size_t(h->samples / step) * layout_.channels > room) break;
        decode(*h);
    }
    const auto count = std::min(sound_.size(), room);
    if (!next_frame()) buffer_.reset();
    if (count) {
        const auto bytes = store_sound(std::span<const float>(sound_).first(count), layout_);
        x.memory.write(x.memory.read<Va>(cells) + used, bytes.data(), bytes.size());
        sound_.erase(sound_.begin(), sound_.begin() + std::ptrdiff_t(count));
        if (const auto hr = Dword(x.invoke(buffer, set_length, used + bytes.size())); failed(hr)) return hr;
        const auto frames = count / layout_.channels;
        x.memory.write(record + 16, std::array{base_ + time_of(written_, layout_.rate), time_of(frames, layout_.rate)});
        written_ += frames;
    }
    x.memory.write(record + 8, sync_point | (count ? has_time | has_length : 0u) | (more() ? incomplete : 0u));
    return count ? s_ok : s_false;
}

static constexpr Method methods[] = {
    MEDIA_METHOD(Mp3MediaObject, GetStreamCount), MEDIA_METHOD(Mp3MediaObject, GetInputStreamInfo), MEDIA_METHOD(Mp3MediaObject, GetOutputStreamInfo),
    MEDIA_METHOD(Mp3MediaObject, GetInputType), MEDIA_METHOD(Mp3MediaObject, GetOutputType), MEDIA_METHOD(Mp3MediaObject, SetInputType),
    MEDIA_METHOD(Mp3MediaObject, SetOutputType), MEDIA_METHOD(Mp3MediaObject, GetInputCurrentType), MEDIA_METHOD(Mp3MediaObject, GetOutputCurrentType),
    MEDIA_METHOD(Mp3MediaObject, GetInputSizeInfo), MEDIA_METHOD(Mp3MediaObject, GetOutputSizeInfo), MEDIA_METHOD(Mp3MediaObject, GetInputMaxLatency),
    MEDIA_METHOD(Mp3MediaObject, SetInputMaxLatency), MEDIA_METHOD(Mp3MediaObject, Flush), MEDIA_METHOD(Mp3MediaObject, Discontinuity),
    MEDIA_METHOD(Mp3MediaObject, AllocateStreamingResources), MEDIA_METHOD(Mp3MediaObject, FreeStreamingResources),
    MEDIA_METHOD(Mp3MediaObject, GetInputStatus), MEDIA_METHOD(Mp3MediaObject, ProcessInput), MEDIA_METHOD(Mp3MediaObject, ProcessOutput),
    MEDIA_METHOD(Mp3MediaObject, Lock),
};
constexpr Interface mp3_object_type{"IMediaObject.Mp3", iid_media_object, nullptr, methods};

} // namespace transmute::win64::media
