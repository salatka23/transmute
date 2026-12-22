#include "win64/media/sound.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <numeric>

namespace transmute::win64::media {

std::optional<SoundLayout> sound_layout(const mf::Items& type) {
    const auto subtype = type.id(mf::mt_subtype);
    SoundLayout l{subtype == mf::audio_float, type.u32(mf::mt_bits, 0), type.u32(mf::mt_channels, 0), type.u32(mf::mt_rate, 0)};
    if (!l.real && subtype != mf::audio_pcm) return {};
    if (l.real ? l.bits != 32 && l.bits != 64 : l.bits != 8 && l.bits != 16 && l.bits != 24 && l.bits != 32) return {};
    if (!l.channels || l.channels > 32 || !l.rate || l.rate > 1'000'000) return {};
    return l;
}

void load_sound(std::span<const Byte> in, const SoundLayout& l, std::vector<float>& out) {
    const auto bytes = l.bits / 8;
    const auto count = in.size() / l.frame() * l.channels;
    out.reserve(out.size() + count);
    const auto* p = in.data();
    for (std::size_t i = 0; i < count; ++i, p += bytes) {
        float v{};
        if (l.real && bytes == 4) std::memcpy(&v, p, 4);
        else if (l.real) { double d; std::memcpy(&d, p, 8); v = float(d); }
        else if (bytes == 1) v = float(int(*p) - 128) / 128;
        else {
            Dword raw = 0;
            std::memcpy(reinterpret_cast<Byte*>(&raw) + 4 - bytes, p, bytes);
            v = float(double(Long(raw)) / 2147483648.0);
        }
        out.push_back(v);
    }
}
std::vector<Byte> store_sound(std::span<const float> in, const SoundLayout& l) {
    const auto bytes = l.bits / 8;
    std::vector<Byte> out(in.size() * bytes);
    auto* p = out.data();
    const double scale = std::ldexp(1.0, int(l.bits) - 1);
    for (const auto v : in) {
        if (l.real && bytes == 4) std::memcpy(p, &v, 4);
        else if (l.real) { const double d = v; std::memcpy(p, &d, 8); }
        else {
            const auto n = std::isnan(v) ? 0 : std::int64_t(std::llround(std::clamp(double(v) * scale, -scale, scale - 1)));
            if (bytes == 1) *p = Byte(n + 128);
            else std::memcpy(p, &n, bytes);
        }
        p += bytes;
    }
    return out;
}

std::vector<float> usual_mix(Dword from, Dword to) {
    std::vector<float> m(std::size_t(from) * to);
    const auto at = [&](Dword o, Dword i) -> float& { return m[std::size_t(o) * from + i]; };
    if (from == 1) for (Dword o = 0; o < std::min(to, 2u); ++o) at(o, 0) = 1;
    else if (to == 1 && from == 2) at(0, 0) = at(0, 1) = 0.5f;
    else if (to <= 2 && from >= 3 && from <= 6) {
        // Order of the speakers: front left and right, center, low frequency, back left and right.
        const float side = std::numbers::sqrt2_v<float> / 2;
        const float whole = 1 / (from == 4 || from == 3 ? 1 + side : 1 + 2 * side);
        const auto add = [&](Dword i, float left, float right) {
            if (to == 2) { at(0, i) = left * whole; at(1, i) = right * whole; }
            else at(0, i) = (left + right) / 2 * whole;
        };
        add(0, 1, 0);
        add(1, 0, 1);
        switch (from) {
        case 3: add(2, side, side); break;
        case 4: add(2, side, 0); add(3, 0, side); break;
        case 5: add(2, side, side); add(3, side, 0); add(4, 0, side); break;
        default: add(2, side, side); add(4, side, 0); add(5, 0, side);
        }
    } else for (Dword i = 0; i < std::min(from, to); ++i) at(i, i) = 1;
    return m;
}
std::vector<float> mix_sound(std::span<const float> in, Dword from, Dword to, std::span<const float> m) {
    std::vector<float> out(in.size() / from * to);
    for (std::size_t f = 0; f < in.size() / from; ++f)
        for (Dword o = 0; o < to; ++o) {
            float v = 0;
            for (Dword i = 0; i < from; ++i) v += m[std::size_t(o) * from + i] * in[f * from + i];
            out[f * to + o] = v;
        }
    return out;
}

Resampler::Resampler(Dword from, Dword to, Dword channels, unsigned half) : channels_(channels) {
    const auto common = std::gcd(from, to);
    step_ = from / common;
    phases_ = to / common;
    cutoff_ = std::min(1.0, double(to) / from);
    half_ = from == to ? 0 : unsigned(std::ceil(std::max(1u, half) / cutoff_));
    filters_.resize(phases_);
}
const std::vector<float>& Resampler::filter(Dword phase) {
    auto& f = filters_[phase];
    if (!f.empty()) return f;
    if (!half_) return f = {1};
    // Taps for the frames from `half_ - 1` before the position to `half_` after it.
    f.resize(2 * half_);
    const double offset = double(phase) / phases_;
    std::vector<double> taps(f.size());
    double sum = 0;
    for (unsigned i = 0; i < taps.size(); ++i) {
        const double x = double(i) - (half_ - 1) - offset, t = std::numbers::pi * x * cutoff_;
        const double w = 0.5 + 0.5 * std::cos(std::numbers::pi * std::clamp(x / half_, -1.0, 1.0));
        sum += taps[i] = (std::abs(t) < 1e-9 ? 1 : std::sin(t) / t) * w;
    }
    for (unsigned i = 0; i < taps.size(); ++i) f[i] = float(taps[i] / sum);
    return f;
}
void Resampler::run(Va end, std::vector<float>& out, bool closed) {
    const auto reach = half_ ? half_ - 1 : 0;
    for (; whole_ < end || (closed && whole_ == end && !part_); part_ += step_, whole_ += part_ / phases_, part_ %= phases_) {
        const auto& f = filter(Dword(part_));
        for (Dword c = 0; c < channels_; ++c) {
            float v = 0;
            for (std::size_t i = 0; i < f.size(); ++i) {
                const auto at = std::int64_t(whole_) + std::int64_t(i) - reach;
                if (at >= std::int64_t(start_) && at < std::int64_t(frames_)) v += f[i] * held_[std::size_t(at - std::int64_t(start_)) * channels_ + c];
            }
            out.push_back(v);
        }
    }
    const auto keep = std::min(frames_, whole_ > reach ? whole_ - reach : 0);
    if (keep > start_) {
        held_.erase(held_.begin(), held_.begin() + std::ptrdiff_t((keep - start_) * channels_));
        start_ = keep;
    }
}
void Resampler::push(std::span<const float> in, std::vector<float>& out) {
    held_.insert(held_.end(), in.begin(), in.end());
    frames_ += in.size() / channels_;
    if (frames_ > half_) run(frames_ - half_, out);
}
void Resampler::finish(std::vector<float>& out) {
    // Up to the last frame, not between it and one that never comes.
    if (frames_) run(frames_ - 1, out, true);
    held_.clear();
    start_ = frames_ = whole_ = part_ = 0;
}

} // namespace transmute::win64::media
