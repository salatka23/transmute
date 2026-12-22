#pragma once

#include "win64/media/mf.hpp"

// Uncompressed sound in memory: sample formats, channel layouts and rates.
namespace transmute::win64::media {

struct SoundLayout { bool real{}; Dword bits{}, channels{}, rate{}; Dword frame() const { return channels * (bits / 8); } };
// The layout of a PCM or floating point type, if this code can handle it.
std::optional<SoundLayout> sound_layout(const mf::Items& type);

void load_sound(std::span<const Byte> in, const SoundLayout& layout, std::vector<float>& out); // appends
std::vector<Byte> store_sound(std::span<const float> in, const SoundLayout& layout);
// Rows are output channels, columns input channels.
std::vector<float> usual_mix(Dword from, Dword to);
std::vector<float> mix_sound(std::span<const float> in, Dword from, Dword to, std::span<const float> matrix);

// A windowed sinc filter between any two rates.
class Resampler {
    Dword channels_, step_, phases_; // the position moves by step/phases frames
    unsigned half_;                  // frames the filter reaches to each side
    double cutoff_;
    std::vector<std::vector<float>> filters_; // by phase, made when needed
    std::vector<float> held_;        // interleaved input
    Va start_{}, frames_{};          // of `held_`, and of all input
    Va whole_{}, part_{};            // the position of the next output frame
    const std::vector<float>& filter(Dword phase);
    void run(Va end, std::vector<float>& out, bool closed = false); // `closed`: a frame right at the end too
public:
    Resampler(Dword from, Dword to, Dword channels, unsigned half = 32);
    void push(std::span<const float> in, std::vector<float>& out);
    void finish(std::vector<float>& out); // what still lacked frames to its right
};

} // namespace transmute::win64::media
