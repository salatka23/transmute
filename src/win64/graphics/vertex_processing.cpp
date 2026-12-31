#include "win64/graphics/vertex_processing.hpp"

#include <algorithm>
#include <cmath>

namespace transmute::win64::d3d9 {

Matrix multiply(const Matrix& a, const Matrix& b) {
    Matrix r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
    return r;
}

Matrix transpose(const Matrix& m) {
    Matrix r{};
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) r[i * 4 + j] = m[j * 4 + i];
    return r;
}

Matrix inverse(const Matrix& m, bool* exists) {
    // Gauss-Jordan elimination with partial pivoting.
    std::array<double,32> a{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) a[i * 8 + j] = m[i * 4 + j];
        a[i * 8 + 4 + i] = 1;
    }
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r) if (std::fabs(a[r * 8 + c]) > std::fabs(a[pivot * 8 + c])) pivot = r;
        if (std::fabs(a[pivot * 8 + c]) < 1e-30) {
            if (exists) *exists = false;
            return identity;
        }
        if (pivot != c) for (int j = 0; j < 8; ++j) std::swap(a[c * 8 + j], a[pivot * 8 + j]);
        const double d = a[c * 8 + c];
        for (int j = 0; j < 8; ++j) a[c * 8 + j] /= d;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = a[r * 8 + c];
            for (int j = 0; j < 8; ++j) a[r * 8 + j] -= f * a[c * 8 + j];
        }
    }
    Matrix r{};
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) r[i * 4 + j] = float(a[i * 8 + 4 + j]);
    return r;
}

std::array<float,4> transform_row(const std::array<float,4>& v, const Matrix& m) {
    std::array<float,4> r{};
    for (int j = 0; j < 4; ++j) r[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
    return r;
}

namespace {

using Vector = std::array<float,3>;
using Color = VertexState::Color;

float dot(const Vector& a, const Vector& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

Vector normalized(const Vector& v) {
    const float length = std::sqrt(dot(v, v));
    return length > 0 ? Vector{v[0] / length, v[1] / length, v[2] / length} : v;
}

Color unpack(std::uint32_t c) {
    return {float(c >> 16 & 255) / 255, float(c >> 8 & 255) / 255, float(c & 255) / 255, float(c >> 24) / 255};
}

std::uint32_t pack(const Color& c) {
    auto byte = [](float v) { return std::uint32_t(std::lround(std::clamp(v, 0.f, 1.f) * 255)); };
    return byte(c[3]) << 24 | byte(c[0]) << 16 | byte(c[1]) << 8 | byte(c[2]);
}

float fog_factor(const VertexState& s, float distance) {
    switch (s.fog) {
    case 1: return std::exp(-distance * s.fog_density);
    case 2: return std::exp(-distance * distance * s.fog_density * s.fog_density);
    default: return s.fog_end == s.fog_start ? 0 : (s.fog_end - distance) / (s.fog_end - s.fog_start);
    }
}

void light_vertex(const VertexState& s, const Vertex& in, const Vector& position, Vector normal, Vertex& out) {
    auto source = [&](std::uint32_t from, const Color& material) {
        if (s.color_vertex && from == 1 && in.has_diffuse) return unpack(in.diffuse);
        if (s.color_vertex && from == 2 && in.has_specular) return unpack(in.specular);
        return material;
    };
    const auto diffuse = source(s.diffuse_source, s.material.diffuse), ambient = source(s.ambient_source, s.material.ambient);
    const auto specular = source(s.specular_source, s.material.specular), emissive = source(s.emissive_source, s.material.emissive);
    if (s.normalize && in.has_normal) normal = normalized(normal);
    Color sum_ambient = s.ambient, sum_diffuse{}, sum_specular{};
    const Vector viewer = s.specular && s.local_viewer && in.has_normal
        ? normalized({-position[0], -position[1], -position[2]}) : Vector{0, 0, -1};
    for (const auto& light : s.lights) {
        auto direction = [&] {
            const auto way = transform_row({light.direction[0], light.direction[1], light.direction[2], 0}, s.view);
            return normalized({way[0], way[1], way[2]});
        };
        Vector to;
        float strength = 1;
        if (light.type == 3) {
            const auto beam = direction();
            to = {-beam[0], -beam[1], -beam[2]};
        } else {
            const auto place = transform_row({light.position[0], light.position[1], light.position[2], 1}, s.view);
            to = {place[0] - position[0], place[1] - position[1], place[2] - position[2]};
            const float distance = std::sqrt(dot(to, to));
            if (distance > light.range) continue;
            if (distance > 0) for (auto& component : to) component /= distance;
            const float divisor = light.attenuation[0] + distance * (light.attenuation[1] + distance * light.attenuation[2]);
            if (divisor > 0) strength = 1 / divisor;
            if (light.type == 2) {
                const float rho = -dot(to, direction()), inner = std::cos(light.theta / 2), outer = std::cos(light.phi / 2);
                if (rho <= outer) continue;
                if (rho < inner) strength *= std::pow((rho - outer) / (inner - outer), light.falloff);
            }
        }
        const float facing = in.has_normal ? std::max(dot(normal, to), 0.f) : 0;
        float shine = 0;
        if (s.specular && facing > 0) {
            const auto half = normalized({to[0] + viewer[0], to[1] + viewer[1], to[2] + viewer[2]});
            shine = std::pow(std::max(dot(normal, half), 0.f), s.material.power);
        }
        for (unsigned i = 0; i < 3; ++i) {
            sum_ambient[i] += strength * light.ambient[i];
            sum_diffuse[i] += strength * facing * light.diffuse[i];
            sum_specular[i] += strength * shine * light.specular[i];
        }
    }
    Color front{0, 0, 0, diffuse[3]}, gloss{0, 0, 0, specular[3]};
    for (unsigned i = 0; i < 3; ++i) {
        front[i] = emissive[i] + ambient[i] * sum_ambient[i] + diffuse[i] * sum_diffuse[i];
        gloss[i] = specular[i] * sum_specular[i];
    }
    out.diffuse = pack(front);
    out.specular = pack(gloss);
}

} // namespace

void VertexState::prepare() {
    world_view = multiply(world, view);
    bool exists = true;
    normal = transpose(inverse(world_view, &exists));
    if (!exists) normal = {};
}

Vertex process_vertex(const VertexState& s, const Vertex& in) {
    Vertex out = in;
    const auto seen = transform_row(in.position, s.world_view);
    const auto clip = transform_row(seen, s.projection);
    const float inverse = clip[3] ? 1 / clip[3] : 1;
    const auto& v = s.viewport;
    // An empty or reversed depth range still separates depths a little.
    const float depth = v.max_z > v.min_z ? v.max_z - v.min_z : 0.001f;
    out.position = {float(v.x) + (1 + clip[0] * inverse) * float(v.width) / 2,
                    float(v.y) + (1 - clip[1] * inverse) * float(v.height) / 2,
                    v.min_z + clip[2] * inverse * depth, inverse};
    const Vector position{seen[0], seen[1], seen[2]};
    if (s.lighting) {
        Vector normal{};
        if (in.has_normal) {
            const auto n = transform_row({in.normal[0], in.normal[1], in.normal[2], 0}, s.normal);
            normal = {n[0], n[1], n[2]};
        }
        light_vertex(s, in, position, normal, out);
    }
    if (s.fog) {
        const auto distance = s.range_fog ? std::sqrt(dot(position, position)) : std::abs(position[2]);
        const auto factor = std::uint32_t(std::lround(std::clamp(fog_factor(s, distance), 0.f, 1.f) * 255));
        out.specular = (out.specular & 0xffffff) | factor << 24;
    }
    return out;
}

} // namespace transmute::win64::d3d9
