#include "win64/media/audio_codec.hpp"

#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <bit>
#include <cmath>

#include "win64/media/audio_toolbox.hpp"

namespace transmute::win64::media {

Wave Wave::parse(std::span<const Byte> data) {
    Wave w;
    std::array<Byte, 18> head{};
    std::copy_n(data.begin(), std::min(data.size(), head.size()), head.begin());
    const auto word = [&](unsigned at) { return Word(head[at] | head[at + 1] << 8); };
    const auto dword = [&](unsigned at) { return Dword(word(at)) | Dword(word(at + 2)) << 16; };
    w.tag = word(0);
    w.channels = word(2);
    w.rate = dword(4);
    w.average = dword(8);
    w.align = word(12);
    w.bits = word(14);
    if (w.tag != tag_pcm && data.size() > 18) {
        const auto extra = data.subspan(18, std::min<std::size_t>(word(16), data.size() - 18));
        w.extra.assign(extra.begin(), extra.end());
    }
    return w;
}

Wave Wave::read(const Memory& m, Va address) {
    std::vector<Byte> data(16);
    m.read(address, data.data(), 16);
    if ((data[0] | data[1] << 8) != tag_pcm) {
        const auto extra = m.read<Word>(address + 16);
        data.resize(18 + extra);
        m.read(address, data.data(), data.size());
    }
    return parse(data);
}

Wave Wave::pcm(Word channels, Dword rate, Word bits) {
    const auto align = Word(channels * ((bits + 7) / 8));
    return {tag_pcm, channels, rate, rate * align, align, bits, {}};
}

std::vector<Byte> Wave::bytes() const {
    std::vector<Byte> out;
    const auto word = [&](Word v) { out.push_back(Byte(v)); out.push_back(Byte(v >> 8)); };
    word(tag); word(channels);
    word(Word(rate)); word(Word(rate >> 16));
    word(Word(average)); word(Word(average >> 16));
    word(align); word(bits); word(Word(extra.size()));
    out.insert(out.end(), extra.begin(), extra.end());
    return out;
}

Word Wave::kind() const {
    if (tag != tag_extensible || extra.size() < 22) return tag;
    constexpr std::array<Byte, 14> tail{0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
    return std::equal(tail.begin(), tail.end(), extra.begin() + 8) ? Word(extra[6] | extra[7] << 8) : Word(0);
}

namespace {

int clamp16(int v) { return std::clamp(v, -32768, 32767); }
std::int16_t le16(const Byte* p) { return std::int16_t(p[0] | p[1] << 8); }
void put16(std::vector<Byte>& out, int v) { out.push_back(Byte(v)); out.push_back(Byte(v >> 8)); }

// ---- PCM ---------------------------------------------------------------

bool valid_pcm(const Wave& w) {
    return w.tag == tag_pcm && (w.channels == 1 || w.channels == 2) && w.rate &&
           (w.bits == 8 || w.bits == 16 || w.bits == 24) && w.align == w.channels * w.bits / 8;
}

int load(const Byte* p, unsigned bits) { // as a 24 bit sample
    if (bits == 8) return (int(*p) - 128) * 65536;
    if (bits == 16) return le16(p) * 256;
    return std::int32_t(Dword(p[0]) << 8 | Dword(p[1]) << 16 | Dword(p[2]) << 24) >> 8;
}
void save(std::vector<Byte>& out, int v, unsigned bits) {
    if (bits == 8) out.push_back(Byte((v >> 16) + 128));
    else if (bits == 16) put16(out, v >> 8);
    else { put16(out, v); out.push_back(Byte(v >> 16)); }
}

struct PcmStream : AudioStream {
    Wave from, to;
    std::uint64_t taken{}, made{};
    std::vector<int> history; // the end of the previous data, in output channels
    PcmStream(const Wave& a, const Wave& b) : from(a), to(b) {}

    void reset() override { taken = made = 0; history.clear(); }

    std::uint64_t target(std::uint64_t frames) const { return (frames * to.rate + from.rate / 2) / from.rate; }

    std::size_t convert(std::span<const Byte> in, std::size_t room, std::vector<Byte>& out) override {
        std::uint64_t frames = in.size() / from.align;
        const auto space = room / to.align;
        if (target(taken + frames) - made > space) frames = std::min<std::uint64_t>(frames, std::uint64_t(space) * from.rate / to.rate);
        while (frames && target(taken + frames) - made > space) --frames;
        const unsigned channels = to.channels, width = from.bits / 8;
        // Equal rates need no intermediate 24-bit stream. Reserve the
        // exact output for fresh buffers, allowing appends to grow normally.
        const bool direct = from.rate == to.rate;
        if (out.empty()) out.reserve((target(taken + frames) - made) * to.align);
        const auto before = history.size() / channels;
        std::vector<int> pcm;
        if (!direct) {
            pcm.reserve(history.size() + frames * channels);
            pcm.insert(pcm.end(), history.begin(), history.end());
        }
        const auto emit = [&](int sample) {
            if (direct) save(out, sample, to.bits);
            else pcm.push_back(sample);
        };
        for (std::uint64_t i = 0; i < frames; ++i) {
            const auto* p = in.data() + i * from.align;
            const int left = load(p, from.bits), right = from.channels == 2 ? load(p + width, from.bits) : left;
            if (channels == 2) {
                emit(left);
                emit(right);
            } else {
                emit(from.channels == 2 ? std::clamp(left + right, -0x800000, 0x7fffff) : left);
            }
        }
        const auto total = pcm.size() / channels;
        if (total) {
            const auto last = target(taken + frames);
            const std::int64_t base = std::int64_t(taken) - std::int64_t(before); // absolute frame of pcm[0]
            const auto frame = [&](std::int64_t n, unsigned c) {
                return pcm[std::clamp<std::int64_t>(n - base, 0, std::int64_t(total) - 1) * channels + c];
            };
            // The smallest step of the output, for rounding.
            const std::int64_t unit = to.bits == 8 ? 65536 : to.bits == 16 ? 256 : 1;
            const std::int64_t a = from.rate, b = to.rate;
            for (; made < last; ++made)
                for (unsigned c = 0; c < channels; ++c) {
                    std::int64_t sum;
                    if (a < b) { // interpolate at made * a / b
                        const auto at = std::int64_t(made) * a;
                        const auto n = at / b, rest = at % b;
                        sum = frame(n, c) * (b - rest) + std::int64_t(frame(n + 1, c)) * rest;
                        sum = floor_div(2 * sum + b * unit - 1, 2 * b * unit);
                    } else { // average from made * a / b on, over a / b
                        auto first = std::int64_t(made) * a, end = first + a;
                        // At the end of the data, less on both sides of the middle.
                        if (const auto over = end - (base + std::int64_t(total)) * b; over > 0 && 2 * over < a) {
                            first += over;
                            end -= over;
                        }
                        const auto length = end - first;
                        sum = 0;
                        for (auto n = first / b; n * b < end; ++n)
                            sum += frame(n, c) * (std::min(end, (n + 1) * b) - std::max(first, n * b));
                        sum = floor_div(2 * sum + length * unit, 2 * length * unit);
                    }
                    save(out, int(std::clamp<std::int64_t>(sum * unit, -0x800000, 0x800000 - unit)), to.bits);
                }
            const auto keep = std::min<std::size_t>(total, a / b + 2);
            history.assign(pcm.end() - std::ptrdiff_t(keep * channels), pcm.end());
        }
        taken += frames;
        if (from.rate == to.rate) made = taken;
        return std::size_t(frames) * from.align;
    }
    static std::int64_t floor_div(std::int64_t n, std::int64_t d) { return n / d - (n % d < 0); }
};

constexpr Dword rates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};

std::vector<Wave> pcm_formats(Word) {
    std::vector<Wave> all;
    for (auto rate : rates)
        for (Word bits : {8, 16})
            for (Word channels : {1, 2}) all.push_back(Wave::pcm(channels, rate, bits));
    return all;
}
std::optional<Wave> suggest_pcm(const Wave& from, Word tag) {
    if (tag && tag != tag_pcm) return {};
    if (!valid_pcm(from)) return {};
    return from;
}
std::unique_ptr<AudioStream> open_pcm(const Wave& from, const Wave& to) {
    if (!valid_pcm(from) || !valid_pcm(to)) return nullptr;
    return std::make_unique<PcmStream>(from, to);
}

// ---- Codecs that work in blocks ----------------------------------------

bool pcm8or16(const Wave& w, const Wave& like) {
    return valid_pcm(w) && w.bits != 24 && w.channels == like.channels && w.rate == like.rate;
}

struct BlockDecoder : AudioStream {
    Wave from, to;
    BlockDecoder(const Wave& a, const Wave& b) : from(a), to(b) {}
    virtual void block(const Byte* in, std::size_t size, std::vector<std::int16_t>& pcm) = 0;
    virtual std::size_t smallest() const = 0;
    std::size_t convert(std::span<const Byte> in, std::size_t room, std::vector<Byte>& out) override {
        std::size_t used = 0;
        std::vector<std::int16_t> pcm;
        while (in.size() - used >= from.align) {
            pcm.clear();
            block(in.data() + used, from.align, pcm);
            const auto bytes = pcm.size() * to.bits / 8;
            // Output that has no room for one block gets the start of it.
            if (out.size() + bytes > room && used) break;
            for (int v : pcm) {
                if (to.bits == 16) put16(out, v);
                else out.push_back(Byte((v >> 8) + 128));
            }
            used += from.align;
            if (out.size() > room) { out.resize(room); break; }
        }
        return used;
    }
};
struct BlockEncoder : AudioStream {
    Wave from, to;
    unsigned samples; // per channel in a block
    BlockEncoder(const Wave& a, const Wave& b, unsigned n) : from(a), to(b), samples(n) {}
    virtual void block(const std::int16_t* pcm, std::vector<Byte>& out) = 0;
    std::size_t convert(std::span<const Byte> in, std::size_t room, std::vector<Byte>& out) override {
        const std::size_t size = std::size_t(samples) * from.align;
        std::size_t used = 0;
        std::vector<std::int16_t> pcm(std::size_t(samples) * from.channels);
        for (; in.size() - used >= size && out.size() + to.align <= room; used += size) {
            for (std::size_t i = 0; i < pcm.size(); ++i)
                pcm[i] = from.bits == 16 ? le16(in.data() + used + 2 * i) : std::int16_t((in[used + i] - 128) * 256);
            block(pcm.data(), out);
        }
        return used;
    }
};

Word block_size(Dword rate, Word channels) { return Word(256 * channels * std::max<Dword>(1, rate / 11000)); }

// ---- Microsoft ADPCM ---------------------------------------------------

constexpr std::array<std::array<int, 2>, 7> ms_coefficients{{{256, 0}, {512, -256}, {0, 0}, {192, 64}, {240, 0}, {460, -208}, {392, -232}}};
constexpr std::array<int, 16> ms_adapt{230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};

struct MsChannel {
    std::array<int, 2> c{};
    int delta{}, first{}, second{}; // the latest sample first
    int decode(unsigned code) {
        const int predicted = (first * c[0] + second * c[1]) / 256;
        const int value = clamp16(predicted + (code & 8 ? int(code) - 16 : int(code)) * delta);
        second = first;
        first = value;
        delta = std::max(16, ms_adapt[code] * delta / 256);
        return value;
    }
    unsigned encode(int sample) {
        const int predicted = (first * c[0] + second * c[1]) / 256;
        const int difference = sample - predicted, half = delta / 2;
        const int code = std::clamp((difference + (difference < 0 ? -half : half)) / delta, -8, 7);
        decode(unsigned(code) & 15);
        return unsigned(code) & 15;
    }
};

Word ms_samples(const Wave& w) { return Word((w.align - 7 * w.channels) * 2 / w.channels + 2); }

Wave ms_format(Word channels, Dword rate) {
    Wave w{tag_adpcm, channels, rate, 0, block_size(rate, channels), 4, {}};
    const auto samples = ms_samples(w);
    w.average = rate * w.align / samples;
    const auto add = [&](int v) { put16(w.extra, v); };
    add(samples);
    add(7);
    for (const auto& c : ms_coefficients) { add(c[0]); add(c[1]); }
    return w;
}
bool valid_ms(const Wave& w) {
    return w.tag == tag_adpcm && (w.channels == 1 || w.channels == 2) && w.rate && w.bits == 4 && w.align > 7 * w.channels &&
           w.extra.size() >= 4;
}

struct MsDecoder : BlockDecoder {
    std::vector<std::array<int, 2>> coefficients;
    MsDecoder(const Wave& a, const Wave& b) : BlockDecoder(a, b) {
        const auto count = std::min<std::size_t>(Word(le16(a.extra.data() + 2)), (a.extra.size() - 4) / 4);
        for (std::size_t i = 0; i < count; ++i) coefficients.push_back({le16(a.extra.data() + 4 + 4 * i), le16(a.extra.data() + 6 + 4 * i)});
        if (coefficients.empty()) coefficients.assign(ms_coefficients.begin(), ms_coefficients.end());
    }
    std::size_t smallest() const override { return 7u * from.channels; }
    void block(const Byte* in, std::size_t size, std::vector<std::int16_t>& pcm) override {
        const unsigned n = from.channels;
        std::array<MsChannel, 2> channel;
        const auto* end = in + size;
        for (unsigned c = 0; c < n; ++c) channel[c].c = coefficients[std::min<std::size_t>(*in++, coefficients.size() - 1)];
        for (unsigned c = 0; c < n; ++c, in += 2) channel[c].delta = le16(in);
        for (unsigned c = 0; c < n; ++c, in += 2) channel[c].first = le16(in);
        for (unsigned c = 0; c < n; ++c, in += 2) channel[c].second = le16(in);
        for (unsigned c = 0; c < n; ++c) pcm.push_back(std::int16_t(channel[c].second));
        for (unsigned c = 0; c < n; ++c) pcm.push_back(std::int16_t(channel[c].first));
        for (; in < end; ++in) {
            pcm.push_back(std::int16_t(channel[0].decode(*in >> 4)));
            pcm.push_back(std::int16_t(channel[n - 1].decode(*in & 15)));
        }
    }
};
struct MsEncoder : BlockEncoder {
    MsEncoder(const Wave& a, const Wave& b) : BlockEncoder(a, b, ms_samples(b)) {}
    void block(const std::int16_t* pcm, std::vector<Byte>& out) override {
        const unsigned n = to.channels;
        std::array<MsChannel, 2> channel;
        std::array<unsigned, 2> chosen{};
        for (unsigned c = 0; c < n; ++c) {
            double best = 1e300;
            for (unsigned p = 0; p < ms_coefficients.size(); ++p) {
                MsChannel trial;
                trial.c = ms_coefficients[p];
                trial.second = pcm[c];
                trial.first = pcm[n + c];
                // Start from the step the first predictions ask for.
                int distance = 0;
                for (unsigned i = 2; i < std::min(samples, 5u); ++i)
                    distance += std::abs(pcm[i * n + c] - (pcm[(i - 1) * n + c] * trial.c[0] + pcm[(i - 2) * n + c] * trial.c[1]) / 256);
                trial.delta = std::clamp(distance / 12, 16, 32767);
                const auto start = trial;
                double error = 0;
                for (unsigned i = 2; i < samples && error < best; ++i) {
                    trial.encode(pcm[i * n + c]);
                    const double e = trial.first - pcm[i * n + c];
                    error += e * e;
                }
                if (error < best) { best = error; chosen[c] = p; channel[c] = start; }
            }
        }
        for (unsigned c = 0; c < n; ++c) out.push_back(Byte(chosen[c]));
        for (unsigned c = 0; c < n; ++c) put16(out, channel[c].delta);
        for (unsigned c = 0; c < n; ++c) put16(out, channel[c].first);
        for (unsigned c = 0; c < n; ++c) put16(out, channel[c].second);
        for (unsigned i = 2 * n; i + 1 < samples * n; i += 2) {
            const auto high = channel[0].encode(pcm[i]);
            out.push_back(Byte(high << 4 | channel[n - 1].encode(pcm[i + 1])));
        }
        out.resize((out.size() + to.align - 1) / to.align * to.align);
    }
};

std::vector<Wave> each_rate(Wave (*make)(Word, Dword)) {
    std::vector<Wave> all;
    for (auto rate : {8000u, 11025u, 22050u, 44100u})
        for (Word channels : {1, 2}) all.push_back(make(channels, rate));
    return all;
}

std::vector<Wave> ms_formats(Word tag) { return tag == tag_pcm ? pcm_formats(tag) : each_rate(ms_format); }
bool valid_ms_side(const Wave& w) { return w.tag == tag_pcm ? valid_pcm(w) && w.bits != 24 : valid_ms(w); }

template<bool (*Valid)(const Wave&), Wave (*Make)(Word, Dword), Word Tag>
std::optional<Wave> suggest_codec(const Wave& from, Word tag) {
    if (from.tag == tag_pcm && (!tag || tag == Tag) && valid_pcm(from) && from.bits != 24) return Make(from.channels, from.rate);
    if (from.tag == Tag && (!tag || tag == tag_pcm) && Valid(from)) return Wave::pcm(from.channels, from.rate, 16);
    return {};
}

std::unique_ptr<AudioStream> open_ms(const Wave& from, const Wave& to) {
    if (valid_ms(from) && pcm8or16(to, from)) return std::make_unique<MsDecoder>(from, to);
    if (valid_ms(to) && pcm8or16(from, to)) return std::make_unique<MsEncoder>(from, to);
    return nullptr;
}

// ---- IMA ADPCM ---------------------------------------------------------

constexpr std::array<int, 89> ima_steps{
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157,
    173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707,
    1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635,
    13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr std::array<int, 8> ima_adapt{-1, -1, -1, -1, 2, 4, 6, 8};

struct ImaChannel {
    int value{}, index{};
    int decode(unsigned code) {
        const int step = ima_steps[index];
        int d = step >> 3;
        if (code & 4) d += step;
        if (code & 2) d += step >> 1;
        if (code & 1) d += step >> 2;
        value = clamp16(code & 8 ? value - d : value + d);
        index = std::clamp(index + ima_adapt[code & 7], 0, 88);
        return value;
    }
    unsigned encode(int sample) {
        int difference = sample - value, step = ima_steps[index];
        unsigned code = 0;
        if (difference < 0) { code = 8; difference = -difference; }
        for (unsigned bit = 4; bit; bit >>= 1, step >>= 1)
            if (difference >= step) { code |= bit; difference -= step; }
        decode(code);
        return code;
    }
};

Word ima_samples(const Wave& w) { return Word((w.align - 4 * w.channels) * 2 / w.channels + 1); }
Wave ima_format(Word channels, Dword rate) {
    Wave w{tag_ima, channels, rate, 0, block_size(rate, channels), 4, {}};
    const auto samples = ima_samples(w);
    w.average = rate * w.align / samples;
    put16(w.extra, samples);
    return w;
}
bool valid_ima(const Wave& w) {
    return w.tag == tag_ima && (w.channels == 1 || w.channels == 2) && w.rate && w.bits == 4 && w.align > 4 * w.channels &&
           !(w.align % (4 * w.channels)) && w.extra.size() >= 2;
}
struct ImaDecoder : BlockDecoder {
    using BlockDecoder::BlockDecoder;
    std::size_t smallest() const override { return 4u * from.channels; }
    void block(const Byte* in, std::size_t size, std::vector<std::int16_t>& pcm) override {
        const unsigned n = from.channels, samples = ima_samples(from);
        pcm.resize(std::size_t(samples) * n);
        for (unsigned c = 0; c < n; ++c) {
            ImaChannel channel{le16(in + 4 * c), std::min<int>(in[4 * c + 2], 88)};
            pcm[c] = std::int16_t(channel.value);
            unsigned i = 1;
            for (std::size_t at = 4 * n + 4 * c; at + 4 <= size; at += 4 * n)
                for (unsigned b = 0; b < 4; ++b)
                    for (auto code : {in[at + b] & 15, in[at + b] >> 4})
                        if (i < samples) pcm[i++ * n + c] = std::int16_t(channel.decode(unsigned(code)));
        }
    }
};
struct ImaEncoder : BlockEncoder {
    std::array<ImaChannel, 2> channel;
    ImaEncoder(const Wave& a, const Wave& b) : BlockEncoder(a, b, ima_samples(b)) {}
    void reset() override { channel = {}; }
    void block(const std::int16_t* pcm, std::vector<Byte>& out) override {
        const unsigned n = to.channels;
        for (unsigned c = 0; c < n; ++c) {
            channel[c].value = pcm[c];
            put16(out, pcm[c]);
            put16(out, channel[c].index);
        }
        for (unsigned i = 1; i + 8 <= samples; i += 8)
            for (unsigned c = 0; c < n; ++c)
                for (unsigned b = 0; b < 8; b += 2) {
                    const auto low = channel[c].encode(pcm[(i + b) * n + c]);
                    out.push_back(Byte(low | channel[c].encode(pcm[(i + b + 1) * n + c]) << 4));
                }
    }
};
std::vector<Wave> ima_formats(Word tag) { return tag == tag_pcm ? pcm_formats(tag) : each_rate(ima_format); }
bool valid_ima_side(const Wave& w) { return w.tag == tag_pcm ? valid_pcm(w) && w.bits != 24 : valid_ima(w); }
std::unique_ptr<AudioStream> open_ima(const Wave& from, const Wave& to) {
    if (valid_ima(from) && pcm8or16(to, from)) return std::make_unique<ImaDecoder>(from, to);
    if (valid_ima(to) && pcm8or16(from, to)) return std::make_unique<ImaEncoder>(from, to);
    return nullptr;
}

// ---- G.711 -------------------------------------------------------------

int expand_mulaw(Byte v) {
    v = ~v;
    const int magnitude = ((((v & 15) << 3) + 0x84) << (v >> 4 & 7)) - 0x84;
    return v & 0x80 ? -magnitude : magnitude;
}
int expand_alaw(Byte v) {
    v ^= 0x55;
    const int segment = v >> 4 & 7;
    int magnitude = (v & 15) << 4 | 8;
    if (segment) magnitude = (magnitude + 0x100) << (segment - 1);
    return v & 0x80 ? magnitude : -magnitude;
}
Byte compress_mulaw(int v) {
    const int sign = v < 0 ? 0x80 : 0;
    v = std::min(v < 0 ? -v : v, 32635) + 0x84;
    const int segment = std::bit_width(unsigned(v)) - 8;
    return Byte(~(sign | segment << 4 | (v >> (segment + 3) & 15)));
}
Byte compress_alaw(int v) {
    const int sign = v < 0 ? 0 : 0x80;
    v = std::min(v < 0 ? -v - 1 : v, 32767);
    const int segment = v >= 256 ? std::bit_width(unsigned(v)) - 8 : 0;
    return Byte((sign | segment << 4 | (v >> (segment ? segment + 3 : 4) & 15)) ^ 0x55);
}
bool valid_g711(const Wave& w) {
    return (w.tag == tag_alaw || w.tag == tag_mulaw) && (w.channels == 1 || w.channels == 2) && w.rate && w.bits == 8 &&
           w.align == w.channels;
}
bool valid_g711_side(const Wave& w) { return w.tag == tag_pcm ? valid_pcm(w) && w.bits != 24 : valid_g711(w); }
struct G711Stream : AudioStream {
    Wave from, to;
    G711Stream(const Wave& a, const Wave& b) : from(a), to(b) {}
    std::size_t convert(std::span<const Byte> in, std::size_t room, std::vector<Byte>& out) override {
        const auto frames = std::min(in.size() / from.align, room / to.align);
        const auto count = frames * from.channels;
        for (std::size_t i = 0; i < count; ++i) {
            const int v = from.tag == tag_alaw ? expand_alaw(in[i]) : from.tag == tag_mulaw ? expand_mulaw(in[i])
                        : from.bits == 16 ? le16(in.data() + 2 * i) : (in[i] - 128) * 256;
            if (to.tag == tag_alaw) out.push_back(compress_alaw(v));
            else if (to.tag == tag_mulaw) out.push_back(compress_mulaw(v));
            else save(out, v * 256, to.bits);
        }
        return frames * from.align;
    }
};
Wave g711_format(Word tag, Word channels, Dword rate) { return {tag, channels, rate, rate * channels, channels, 8, {}}; }
std::vector<Wave> g711_formats(Word tag) {
    if (tag == tag_pcm) return pcm_formats(tag);
    std::vector<Wave> all;
    for (auto rate : {8000u, 11025u, 22050u, 44100u})
        for (Word channels : {1, 2}) all.push_back(g711_format(tag, channels, rate));
    return all;
}
std::optional<Wave> suggest_g711(const Wave& from, Word tag) {
    if (from.tag == tag_pcm && (!tag || tag == tag_alaw || tag == tag_mulaw) && valid_pcm(from) && from.bits != 24)
        return g711_format(tag ? tag : tag_mulaw, from.channels, from.rate);
    if (valid_g711(from) && (!tag || tag == tag_pcm)) return Wave::pcm(from.channels, from.rate, 16);
    return {};
}
std::unique_ptr<AudioStream> open_g711(const Wave& from, const Wave& to) {
    if ((valid_g711(from) && pcm8or16(to, from)) || (valid_g711(to) && pcm8or16(from, to))) return std::make_unique<G711Stream>(from, to);
    return nullptr;
}

// ---- The platform's decoders -------------------------------------------

// Frames of an MPEG audio layer 3 stream.
struct MpegHeader { Dword rate{}, samples{}, bytes{}; unsigned channels{}; };
std::optional<MpegHeader> mpeg_header(std::span<const Byte> p) {
    if (p.size() < 4 || p[0] != 0xff || (p[1] & 0xe0) != 0xe0) return {};
    const unsigned version = p[1] >> 3 & 3, layer = p[1] >> 1 & 3, bitrate = p[2] >> 4, rate = p[2] >> 2 & 3;
    if (version == 1 || layer != 1 || !bitrate || bitrate == 15 || rate == 3) return {};
    constexpr Word v1[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    constexpr Word v2[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    constexpr Dword base[] = {44100, 48000, 32000};
    MpegHeader h;
    h.rate = base[rate] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    h.samples = version == 3 ? 1152 : 576;
    h.bytes = h.samples / 8 * 1000 * (version == 3 ? v1 : v2)[bitrate] / h.rate + (p[2] >> 1 & 1);
    h.channels = p[3] >> 6 == 3 ? 1 : 2;
    return h;
}

struct HostDecoder : AudioStream {
    Wave from, to;
    AudioConverterRef converter{};
    std::vector<Byte> pending;  // of the input
    std::vector<Byte> ready;    // of the output
    std::vector<Byte> packet;   // being read by the converter
    bool supplied{};
    AudioStreamPacketDescription description{};

    HostDecoder(const Wave& a, const Wave& b) : from(a), to(b) {}
    ~HostDecoder() override { if (converter) AudioConverterDispose(converter); }

    bool open() {
        AudioStreamBasicDescription in{}, out{};
        in.mSampleRate = out.mSampleRate = from.rate;
        in.mChannelsPerFrame = from.channels;
        if (from.tag == tag_mp3) {
            in.mFormatID = kAudioFormatMPEGLayer3;
            in.mFramesPerPacket = from.rate >= 32000 ? 1152 : 576;
        } else {
            in.mFormatID = kAudioFormatMicrosoftGSM;
            in.mFramesPerPacket = 320;
            in.mBytesPerPacket = 65;
        }
        out.mFormatID = kAudioFormatLinearPCM;
        out.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
        out.mBitsPerChannel = 16;
        out.mChannelsPerFrame = to.channels;
        out.mBytesPerFrame = out.mBytesPerPacket = 2u * to.channels;
        out.mFramesPerPacket = 1;
        if (AudioConverterNew(&in, &out, &converter)) return false;
        // Every frame of the stream is wanted, the first ones included.
        AudioConverterPrimeInfo prime{};
        AudioConverterSetProperty(converter, kAudioConverterPrimeInfo, sizeof(prime), &prime);
        return true;
    }
    void reset() override {
        if (converter) AudioConverterReset(converter);
        pending.clear();
        ready.clear();
    }

    static OSStatus supply(AudioConverterRef, UInt32* packets, AudioBufferList* data, AudioStreamPacketDescription** descriptions, void* self) {
        auto& d = *static_cast<HostDecoder*>(self);
        if (d.supplied) {
            *packets = 0;
            return 'more';
        }
        d.supplied = true;
        *packets = 1;
        data->mBuffers[0].mData = d.packet.data();
        data->mBuffers[0].mDataByteSize = UInt32(d.packet.size());
        data->mBuffers[0].mNumberChannels = d.from.channels;
        d.description = {0, 0, UInt32(d.packet.size())};
        if (descriptions) *descriptions = &d.description;
        return noErr;
    }
    void decode() {
        supplied = false;
        std::array<Byte, 1152 * 4> pcm;
        for (;;) {
            AudioBufferList list;
            list.mNumberBuffers = 1;
            list.mBuffers[0] = {to.channels, UInt32(pcm.size()), pcm.data()};
            UInt32 frames = UInt32(pcm.size()) / (2u * to.channels);
            const auto status = AudioConverterFillComplexBuffer(converter, supply, this, &frames, &list, nullptr);
            const auto bytes = std::min<std::size_t>(std::size_t(frames) * 2 * to.channels, pcm.size());
            if (to.bits == 16) ready.insert(ready.end(), pcm.begin(), pcm.begin() + long(bytes));
            else for (std::size_t i = 0; i < bytes; i += 2) ready.push_back(Byte(pcm[i + 1] ^ 0x80));
            if (status || !frames) break;
        }
    }
    std::size_t convert(std::span<const Byte> in, std::size_t room, std::vector<Byte>& out) override {
        std::size_t used = 0;
        const auto flush = [&] {
            const auto n = std::min(ready.size(), (room - out.size()) / to.align * to.align);
            out.insert(out.end(), ready.begin(), ready.begin() + long(n));
            ready.erase(ready.begin(), ready.begin() + long(n));
        };
        flush();
        while (ready.empty()) {
            std::size_t want = from.align;
            if (from.tag == tag_mp3) {
                // Find the next frame, passing over tags and padding.
                std::size_t skip = 0;
                while (pending.size() - skip >= 4 && !mpeg_header(std::span(pending).subspan(skip))) ++skip;
                pending.erase(pending.begin(), pending.begin() + long(skip));
                const auto header = mpeg_header(pending);
                want = header ? header->bytes : 4;
                if (pending.size() < 4) want = 4;
            }
            if (pending.size() < want) {
                const auto n = std::min(want - pending.size(), in.size() - used);
                if (!n) break;
                pending.insert(pending.end(), in.begin() + long(used), in.begin() + long(used + n));
                used += n;
                continue;
            }
            if (want == 4 && from.tag == tag_mp3) continue;
            packet.assign(pending.begin(), pending.begin() + long(want));
            pending.erase(pending.begin(), pending.begin() + long(want));
            decode();
            flush();
        }
        return used;
    }
};

bool valid_mp3(const Wave& w) {
    // wID MPEGLAYER3_ID_MPEG and the rest of MPEGLAYER3WAVEFORMAT
    return w.tag == tag_mp3 && (w.channels == 1 || w.channels == 2) && w.rate && w.extra.size() >= 12 &&
           (w.extra[0] | w.extra[1] << 8) == 1;
}
bool valid_mp3_side(const Wave& w) { return w.tag == tag_pcm ? valid_pcm(w) && w.bits != 24 : valid_mp3(w); }
Wave mp3_format(Word channels, Dword rate, Dword kilobits) {
    const auto samples = rate >= 32000 ? 1152u : 576u;
    const auto frame = samples / 8 * kilobits * 1000 / rate;
    Wave w{tag_mp3, channels, rate, kilobits * 125, 1, 0, {}};
    put16(w.extra, 1);
    put16(w.extra, 2); // MPEGLAYER3_FLAG_PADDING_OFF
    put16(w.extra, 0);
    put16(w.extra, int(frame));
    put16(w.extra, 1);
    put16(w.extra, 1393);
    return w;
}
std::vector<Wave> mp3_formats(Word tag) {
    if (tag == tag_pcm) return pcm_formats(tag);
    std::vector<Wave> all;
    for (auto rate : {48000u, 44100u, 32000u, 24000u, 22050u, 16000u, 12000u, 11025u, 8000u})
        for (Dword bits : {320, 256, 224, 192, 160, 128, 112, 96, 80, 64, 56, 48, 40, 32, 24, 16, 8}) {
            if (rate >= 32000 ? bits < 32 : bits > 160) continue;
            if (rate < 16000 && bits > 64) continue;
            for (Word channels : {2, 1}) all.push_back(mp3_format(channels, rate, bits));
        }
    return all;
}
std::optional<Wave> suggest_mp3(const Wave& from, Word tag) {
    if (!valid_mp3(from) || (tag && tag != tag_pcm)) return {};
    return Wave::pcm(from.channels, from.rate, 16);
}
std::unique_ptr<AudioStream> open_mp3(const Wave& from, const Wave& to) {
    if (!valid_mp3(from) || !pcm8or16(to, from)) return nullptr;
    auto d = std::make_unique<HostDecoder>(from, to);
    return d->open() ? std::move(d) : nullptr;
}

bool valid_gsm(const Wave& w) {
    return w.tag == tag_gsm && w.channels == 1 && w.rate && w.align == 65 && w.extra.size() >= 2 && (w.extra[0] | w.extra[1] << 8) == 320;
}
bool valid_gsm_side(const Wave& w) { return w.tag == tag_pcm ? valid_pcm(w) && w.bits != 24 : valid_gsm(w); }
std::vector<Wave> gsm_formats(Word tag) {
    if (tag == tag_pcm) return pcm_formats(tag);
    std::vector<Wave> all;
    for (auto rate : {8000u, 11025u, 22050u, 44100u}) all.push_back({tag_gsm, 1, rate, rate * 65 / 320, 65, 0, {0x40, 1}});
    return all;
}
std::optional<Wave> suggest_gsm(const Wave& from, Word tag) {
    if (!valid_gsm(from) || (tag && tag != tag_pcm)) return {};
    return Wave::pcm(1, from.rate, 16);
}
std::unique_ptr<AudioStream> open_gsm(const Wave& from, const Wave& to) {
    if (!valid_gsm(from) || !pcm8or16(to, from)) return nullptr;
    auto d = std::make_unique<HostDecoder>(from, to);
    return d->open() ? std::move(d) : nullptr;
}

constexpr AudioCodec::Tag pcm_tags[] = {{tag_pcm, u"PCM", 16}};
constexpr AudioCodec::Tag ima_tags[] = {{tag_pcm, u"PCM", 16}, {tag_ima, u"IMA ADPCM", 20}};
constexpr AudioCodec::Tag ms_tags[] = {{tag_pcm, u"PCM", 16}, {tag_adpcm, u"Microsoft ADPCM", 50}};
constexpr AudioCodec::Tag g711_tags[] = {{tag_pcm, u"PCM", 16}, {tag_alaw, u"CCITT A-Law", 18}, {tag_mulaw, u"CCITT u-Law", 18}};
constexpr AudioCodec::Tag gsm_tags[] = {{tag_pcm, u"PCM", 16}, {tag_gsm, u"GSM 6.10", 20}};
constexpr AudioCodec::Tag mp3_tags[] = {{tag_pcm, u"PCM", 16}, {tag_mp3, u"MPEG Layer-3", 30}};

const AudioCodec codecs[] = {
    {u"MS-PCM", u"Microsoft PCM Converter", 38, 1, 2, pcm_tags, pcm_formats, suggest_pcm, valid_pcm, open_pcm},
    {u"Microsoft IMA ADPCM", u"Microsoft IMA ADPCM CODEC", 34, 1, 1, ima_tags, ima_formats,
     suggest_codec<valid_ima, ima_format, tag_ima>, valid_ima_side, open_ima},
    {u"MS-ADPCM", u"Microsoft ADPCM CODEC", 33, 1, 1, ms_tags, ms_formats, suggest_codec<valid_ms, ms_format, tag_adpcm>,
     valid_ms_side, open_ms},
    {u"Microsoft CCITT G.711", u"Microsoft CCITT G.711 A-Law and u-Law CODEC", 37, 1, 1, g711_tags, g711_formats, suggest_g711,
     valid_g711_side, open_g711},
    {u"Microsoft GSM 6.10", u"Microsoft GSM 6.10 Audio CODEC (decoder)", 36, 1, 1, gsm_tags, gsm_formats, suggest_gsm, valid_gsm_side, open_gsm},
    {u"MPEG Layer-3 Codec", u"MPEG Layer-3 Audio Codec (decoder)", 9, 172, 1, mp3_tags, mp3_formats, suggest_mp3, valid_mp3_side, open_mp3},
};

struct Chain : AudioStream {
    std::unique_ptr<AudioStream> first, second;
    std::size_t scale; // how much the second step can grow its input
    std::vector<Byte> middle;
    std::size_t convert(std::span<const Byte> in, std::size_t room, std::vector<Byte>& out) override {
        const auto limit = std::max<std::size_t>(room / scale, 4096);
        const auto used = middle.size() < limit ? first->convert(in, limit, middle) : 0;
        const auto taken = second->convert(middle, room, out);
        middle.erase(middle.begin(), middle.begin() + long(taken));
        if (middle.empty() && middle.capacity() > (1u << 20)) std::vector<Byte>().swap(middle);
        return used;
    }
    void reset() override { first->reset(); second->reset(); std::vector<Byte>().swap(middle); }
};

} // namespace

std::span<const AudioCodec> audio_codecs() { return codecs; }

std::unique_ptr<AudioStream> open_audio(const Wave& from, const Wave& to) {
    for (const auto& c : codecs)
        if (auto s = c.open(from, to)) return s;
    for (const auto& c : codecs) {
        const auto middle = from.tag == tag_pcm ? std::optional(Wave::pcm(to.channels, to.rate, 16)) : c.suggest(from, tag_pcm);
        if (!middle) continue;
        auto first = c.open(from, *middle);
        if (!first && from.tag == tag_pcm) first = open_pcm(from, *middle);
        if (!first) continue;
        for (const auto& d : codecs)
            if (auto second = d.open(*middle, to)) {
                auto chain = std::make_unique<Chain>();
                chain->first = std::move(first);
                chain->second = std::move(second);
                chain->scale = 1 + to.average / std::max<Dword>(1, middle->average);
                return chain;
            }
    }
    return nullptr;
}

std::u16string format_text(const Wave& w) {
    char text[96];
    const char* channels = w.channels == 1 ? "Mono" : w.channels == 2 ? "Stereo" : "Multichannel";
    const double rate = w.rate / 1000.0;
    if (w.tag == tag_mp3 || w.tag == tag_gsm)
        std::snprintf(text, sizeof(text), "%.0f kBit/s, %u Hz, %s", w.average * 8 / 1000.0, w.rate, channels);
    else std::snprintf(text, sizeof(text), "%.3f kHz, %u Bit, %s", rate, w.bits, channels);
    return widen(text);
}

std::vector<float> to_float(const Wave& w, std::span<const Byte> data) {
    const auto kind = w.kind();
    const std::size_t width = w.bits / 8;
    std::vector<float> out;
    if (!width) return out;
    out.reserve(data.size() / width);
    for (std::size_t i = 0; i + width <= data.size(); i += width) {
        const auto* p = data.data() + i;
        if (kind == tag_float && width == 4) {
            float f;
            std::memcpy(&f, p, 4);
            out.push_back(std::isfinite(f) ? f : 0);
        } else if (width == 4) {
            std::int32_t v;
            std::memcpy(&v, p, 4);
            out.push_back(float(v / 2147483648.0));
        } else {
            out.push_back(float(load(p, w.bits)) / 8388608.0f);
        }
    }
    return out;
}

} // namespace transmute::win64::media
