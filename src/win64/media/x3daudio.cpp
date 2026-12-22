#include "win64/media/core.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

// X3DAudio: how loud a source in space is in every speaker, and what else
// follows from its place. The documentation leaves open how a sound between
// two speakers is shared. Here both together keep its power.
namespace transmute::win64::media {
namespace {

constexpr double pi = std::numbers::pi;
struct Vector { float x{}, y{}, z{}; };
double dot(const Vector& a, const Vector& b) { return double(a.x) * b.x + double(a.y) * b.y + double(a.z) * b.z; }
Vector cross(const Vector& a, const Vector& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vector minus(const Vector& a, const Vector& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
double length(const Vector& a) { return std::sqrt(dot(a, a)); }
// The angle of a direction to an axis.
double angle(const Vector& axis, const Vector& way) {
    const auto n = length(axis) * length(way);
    return n > 0 ? std::acos(std::clamp(dot(axis, way) / n, -1.0, 1.0)) : 0;
}

// The structures are packed. Pointers are read as two halves.
struct Address {
    std::array<Dword, 2> half{};
    operator Va() const { return half[0] | Va{half[1]} << 32; }
};
struct Cone { float inner, outer, inner_volume, outer_volume, inner_low, outer_low, inner_reverb, outer_reverb; };
struct Listener { Vector front, top, position, velocity; Address cone; };
struct Emitter {
    Address cone;
    Vector front, top, position, velocity;
    float radius, radius_angle;
    Dword channels;
    float channel_radius;
    Address azimuths, volume, low_effects, direct, reverb_filter, reverb;
    float scale, doppler;
};
struct Settings {
    Address matrix, delays;
    Dword from, to;
    float direct, reverb_filter, reverb, doppler, angle, distance, emitter_speed, listener_speed;
};
static_assert(sizeof(Listener) == 56 && sizeof(Emitter) == 128 && sizeof(Settings) == 56);
struct Handle { Dword mask, channels; float speed; std::array<Dword, 2> rest; };
static_assert(sizeof(Handle) == 20);

constexpr Dword low_frequency = 8;

// A curve over the distance in units of its scale, or a default.
struct Curve {
    std::vector<std::array<float, 2>> points;
    static Curve read(Context& x, Va at, std::initializer_list<std::array<float, 2>> usual) {
        if (!at) return {usual};
        const auto points = x.memory.read<Va>(at);
        return {read_array<std::array<float, 2>>(x.memory, points, std::min<Dword>(x.memory.read<Dword>(at + 8), 4096))};
    }
    double at(double where) const {
        if (points.empty()) return where > 1 ? 1 / where : 1; // the inverse square law
        for (std::size_t i = 0; i < points.size(); ++i) {
            if (where > points[i][0]) continue;
            if (!i) return points[0][1];
            const auto [x0, y0] = points[i - 1];
            const auto [x1, y1] = points[i];
            return x1 > x0 ? y0 + (where - x0) / (x1 - x0) * (y1 - y0) : y1;
        }
        return points.back()[1];
    }
};

struct Scaled { double volume{1}, low{1}, reverb{1}; };
Scaled through(Context& x, Va at, double away) {
    if (!at) return {};
    const auto c = x.memory.read<Cone>(at);
    const auto part = away <= c.inner / 2 ? 0 : away >= c.outer / 2 ? 1 : (away - c.inner / 2) / (c.outer / 2 - c.inner / 2);
    const auto between = [&](float a, float b) { return a + part * (b - a); };
    return {between(c.inner_volume, c.outer_volume), between(c.inner_low, c.outer_low), between(c.inner_reverb, c.outer_reverb)};
}

// Where the speakers of a mask stand, clockwise from the front.
std::vector<double> azimuths(Dword mask) {
    static constexpr double of[] = {-45, 45, 0, 0, -135, 135, -22.5, 22.5, 180, -90, 90, 0, -45, 0, 45, -135, 180, 135};
    std::vector<double> out;
    for (unsigned bit = 0; bit < std::size(of); ++bit) if (mask >> bit & 1) out.push_back(of[bit] * pi / 180);
    if (mask == 3) out = {-pi / 2, pi / 2};
    return out;
}

// Shares a sound from one direction among the speakers.
void place(std::span<const double> speakers, Dword low, double azimuth, double near, double volume, std::span<double> out) {
    std::ptrdiff_t left = -1, right = -1;
    double to_left = 7, to_right = 7;
    std::size_t heard = 0;
    for (std::size_t i = 0; i < speakers.size(); ++i) {
        if (i == low) continue;
        ++heard;
        const auto ahead = std::fmod(speakers[i] - azimuth + 6 * pi, 2 * pi), behind = ahead ? 2 * pi - ahead : 0;
        if (ahead < to_right) to_right = ahead, right = std::ptrdiff_t(i);
        if (behind < to_left) to_left = behind, left = std::ptrdiff_t(i);
    }
    if (!heard) return;
    const auto far = volume * (1 - near);
    if (left == right || to_left + to_right <= 0) out[std::size_t(left)] += far;
    else {
        const auto part = to_left / (to_left + to_right) * pi / 2;
        out[std::size_t(left)] += far * std::cos(part);
        out[std::size_t(right)] += far * std::sin(part);
    }
    // Inside the inner radius it spreads to all of them.
    for (std::size_t i = 0; i < speakers.size(); ++i) if (i != low) out[i] += volume * near / std::sqrt(double(heard));
}

template<bool old> Va X3DAudioInitialize(Context& x) {
    const auto mask = x.u32(0);
    const auto speed = x.call.fp<float>(1);
    if (!mask || !(speed > 0) || !x.arg(2)) return old ? Va{s_ok} : Va{e_invalid_arg};
    x.put(2, Handle{mask, Dword(std::popcount(mask)), speed, {}});
    return s_ok;
}

Va X3DAudioCalculate(Context& x) {
    if (!x.arg(0) || !x.arg(1) || !x.arg(2) || !x.arg(4)) return 0;
    const auto h = x.memory.read<Handle>(x.arg(0));
    const auto l = x.memory.read<Listener>(x.arg(1));
    const auto e = x.memory.read<Emitter>(x.arg(2));
    const auto flags = x.u32(3);
    auto s = x.memory.read<Settings>(x.arg(4));

    const auto to_listener = minus(l.position, e.position), to_emitter = minus(e.position, l.position);
    const auto distance = length(to_listener);
    const auto where = distance / std::max(e.scale, 1e-30f);
    const auto emitted = e.channels == 1 ? through(x, e.cone, angle(e.front, to_listener)) : Scaled{};
    const auto received = through(x, l.cone, angle(l.front, to_emitter));
    s.distance = float(distance);

    if (flags & 1 && s.matrix) {
        const auto speakers = azimuths(h.mask);
        const auto low = h.mask & low_frequency ? Dword(std::popcount(h.mask & (low_frequency - 1))) : ~0u;
        const auto volume = Curve::read(x, e.volume, {}), low_volume = Curve::read(x, e.low_effects, {});
        const auto right = cross(l.top, l.front), emitter_right = cross(e.top, e.front);
        const auto angles = e.channels > 1 && e.azimuths ? read_array<float>(x.memory, e.azimuths, std::min(e.channels, 64u)) : std::vector<float>(1);
        std::vector<float> matrix(std::size_t{s.from} * s.to);
        for (Dword c = 0; c < std::min<std::size_t>(s.from, angles.size()); ++c) {
            std::vector<double> out(std::max<std::size_t>(speakers.size(), s.to));
            if (e.channels > 1 && angles[c] >= float(2 * pi) - 1e-5f) { // a low frequency channel
                if (low < out.size()) out[low] = low_volume.at(where);
            } else {
                auto way = to_emitter;
                if (e.channels > 1) {
                    const auto a = std::sin(angles[c]) * e.channel_radius, b = std::cos(angles[c]) * e.channel_radius;
                    way = {way.x + emitter_right.x * a + e.front.x * b, way.y + emitter_right.y * a + e.front.y * b, way.z + emitter_right.z * a + e.front.z * b};
                }
                const auto away = length(way);
                const auto across = dot(way, right), ahead = dot(way, l.front);
                double near = 0;
                if (!(away > 0)) near = 1;
                else {
                    if (e.radius > 0 && away < e.radius) near = 1 - away / e.radius;
                    const auto height = std::acos(std::clamp(std::hypot(across, ahead) / away, 0.0, 1.0));
                    if (const auto level = pi / 2 - height; e.radius_angle > 0 && level < e.radius_angle) near = std::max(near, 1 - level / e.radius_angle);
                }
                const auto loud = volume.at(away / std::max(e.scale, 1e-30f)) * emitted.volume * received.volume;
                place(speakers, low, std::atan2(across, ahead), near, loud, out);
                if (flags & 0x20000 && low < out.size()) out[low] += loud / s.from; // X3DAUDIO_CALCULATE_REDIRECT_TO_LFE
                if (flags & 0x10000 && h.mask & 4) out[std::size_t(std::popcount(h.mask & 3))] = 0; // _ZEROCENTER
            }
            for (Dword o = 0; o < s.to; ++o) matrix[std::size_t{o} * s.from + c] = float(out[o]);
        }
        x.memory.write(s.matrix, matrix.data(), 4 * matrix.size());
    }
    if (flags & 2 && s.delays && s.to == 2) {
        // The way around a head of 20 centimetres.
        const auto side = distance > 0 ? dot(to_emitter, cross(l.top, l.front)) / distance : 0;
        const auto late = float(0.2 / 343.5 * 1000 * std::abs(side));
        x.memory.write(s.delays, std::array{side > 0 ? late : 0.0f, side < 0 ? late : 0.0f});
    }
    const auto low = std::min(1.0, emitted.low * received.low);
    if (flags & 4) s.direct = float(std::clamp(Curve::read(x, e.direct, {{0.0f, 1.0f}, {1.0f, 0.75f}}).at(where) * low, 0.0, 1.0));
    if (flags & 8) s.reverb_filter = float(std::clamp(Curve::read(x, e.reverb_filter, {{0.0f, 0.75f}, {1.0f, 0.75f}}).at(where) * low, 0.0, 1.0));
    if (flags & 0x10) s.reverb = float(Curve::read(x, e.reverb, {{0.0f, 1.0f}, {1.0f, 0.0f}}).at(where) * emitted.reverb * received.reverb);
    if (flags & 0x20) {
        s.emitter_speed = distance > 0 ? float(dot(e.velocity, to_listener) / distance) : 0;
        s.listener_speed = distance > 0 ? float(dot(l.velocity, to_listener) / distance) : 0;
        const auto limit = double(h.speed) * 0.999;
        const auto from = std::min(double(s.emitter_speed) * e.doppler, limit), at = std::min(double(s.listener_speed) * e.doppler, limit);
        s.doppler = float((h.speed - at) / (h.speed - from));
    }
    if (flags & 0x40) s.angle = float(angle(e.front, to_listener));
    x.put(4, s);
    return 0;
}

} // namespace

std::span<const Export> x3daudio_exports() {
#define X3DAUDIO(dll, old) {dll, "X3DAudioCalculate", X3DAudioCalculate}, {dll, "X3DAudioInitialize", X3DAudioInitialize<old>}
    static constexpr Export exports[] = {
        X3DAUDIO("x3daudio1_0.dll", true), X3DAUDIO("x3daudio1_1.dll", true), X3DAUDIO("x3daudio1_2.dll", true), X3DAUDIO("x3daudio1_3.dll", true),
        X3DAUDIO("x3daudio1_4.dll", true), X3DAUDIO("x3daudio1_5.dll", true), X3DAUDIO("x3daudio1_6.dll", true), X3DAUDIO("x3daudio1_7.dll", true),
        {"xaudio2_8.dll", "X3DAudioCalculate", X3DAudioCalculate, 5}, {"xaudio2_8.dll", "X3DAudioInitialize", X3DAudioInitialize<false>, 6},
        {"xaudio2_9.dll", "X3DAudioCalculate", X3DAudioCalculate, 5}, {"xaudio2_9.dll", "X3DAudioInitialize", X3DAudioInitialize<false>, 6},
    };
    return exports;
}

} // namespace transmute::win64::media
