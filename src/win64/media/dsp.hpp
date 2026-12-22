#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <utility>
#include <vector>

// The parts that sound effects are made of.
namespace transmute::win64::media::dsp {

constexpr double pi = std::numbers::pi;
inline double gain(double decibels) { return std::pow(10.0, decibels / 20); }

// A line of past samples to read from at any distance.
class Delay {
    std::vector<float> line_;
    std::size_t at_{};
public:
    void resize(double samples) { line_.assign(std::size_t(std::max(1.0, samples)) + 2, 0); at_ = 0; }
    float read(double back) const {
        back = std::clamp(back, 0.0, double(line_.size() - 2));
        const auto whole = std::size_t(back);
        const auto a = line_[(at_ + line_.size() - whole) % line_.size()], b = line_[(at_ + line_.size() - whole - 1) % line_.size()];
        return a + float(back - double(whole)) * (b - a);
    }
    void write(float value) { at_ = (at_ + 1) % line_.size(); line_[at_] = value; }
};

struct LowPass {
    double keep{}, last{};
    void tune(double cutoff, double rate) { keep = std::exp(-2 * pi * cutoff / rate); }
    double run(double in) { return last = in + keep * (last - in); }
};

// A second order filter that raises or lowers a band.
struct Peak {
    double b0{1}, b1{}, b2{}, a1{}, a2{}, x1{}, x2{}, y1{}, y2{};
    void tune(double center, double octaves, double decibels, double rate) {
        const auto w = 2 * pi * std::min(center, rate * 0.49) / rate, a = std::pow(10.0, decibels / 40);
        const auto alpha = std::sin(w) * std::sinh(std::numbers::ln2 / 2 * octaves * w / std::sin(w)), a0 = 1 + alpha / a;
        b0 = (1 + alpha * a) / a0;
        b1 = a1 = -2 * std::cos(w) / a0;
        b2 = (1 - alpha * a) / a0;
        a2 = (1 - alpha / a) / a0;
    }
    double run(double in) {
        const auto out = b0 * in + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = std::exchange(x1, in);
        y2 = std::exchange(y1, out);
        return out;
    }
};

// Comb filters whose loops lose the high tones faster, and two all-pass
// filters to blur them, for two ears.
struct ReverbTail {
    static constexpr double combs[] = {29.7, 37.1, 41.1, 43.7}, blurs[] = {5.0, 1.7}; // milliseconds
    struct Side {
        Delay input, comb[4], blur[2];
        LowPass damp[4], tone;
    } sides[2];
    double loop[4]{};
    double rate{};
    void build(double sample_rate, double seconds, double high_ratio, double longest) {
        rate = sample_rate;
        for (int s : {0, 1}) {
            sides[s] = {};
            sides[s].input.resize(rate * longest);
            for (int i = 0; i < 4; ++i) {
                const auto time = combs[i] / 1000 * (s ? 1.03 : 1); // the ears differ a little
                sides[s].comb[i].resize(rate * time);
                loop[i] = std::pow(10.0, -3 * time / seconds);
                // The part of the loop's gain that is left at 5 kHz.
                const auto high = std::clamp(std::pow(10.0, -3 * time / (seconds * std::max(0.001, high_ratio))) / loop[i], 1e-4, 1.0);
                sides[s].damp[i].tune(high > 0.999 ? rate : 5000 * high / std::sqrt(1.0001 - high * high), rate);
            }
            for (int i = 0; i < 2; ++i) sides[s].blur[i].resize(rate * blurs[i] / 1000);
        }
    }
    double tail(int s, double in) {
        auto& side = sides[s];
        double sum{};
        for (int i = 0; i < 4; ++i) {
            const auto late = side.comb[i].read(rate * combs[i] / 1000 * (s ? 1.03 : 1) - 1);
            side.comb[i].write(float(in + side.damp[i].run(late) * loop[i]));
            sum += late / 4;
        }
        for (int i = 0; i < 2; ++i) {
            const auto late = side.blur[i].read(rate * blurs[i] / 1000 - 1), entry = float(sum + 0.7 * late);
            side.blur[i].write(entry);
            sum = late - 0.7 * entry;
        }
        return sum;
    }
};

} // namespace transmute::win64::media::dsp
