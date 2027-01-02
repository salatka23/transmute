#include "win64/graphics/dxbc.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Dword = std::uint32_t;
using namespace transmute::win64;

void require(bool condition, std::string_view message, int line) {
    if (!condition) {
        std::cerr << "FAIL line " << line << ": " << message << "\n";
        std::exit(1);
    }
}

#define CHECK(cond, msg) require((cond), (msg), __LINE__)

constexpr Dword kTagDxbc = 0x43425844u;
constexpr Dword kTagIsgn = 0x4e475349u;
constexpr Dword kTagOsgn = 0x4e47534fu;
constexpr Dword kTagShdr = 0x52444853u;
constexpr Dword kTagShex = 0x58454853u;
constexpr Dword kTagStat = 0x54415453u;
constexpr Dword kTagRdef = 0x46454452u;
constexpr Dword kTagSfi0 = 0x30494653u;
constexpr Dword kTagSdbg = 0x47424453u;

struct SigEntry {
    std::string name;
    Dword index{};
    Dword system{};
    Dword type{3};
    Dword reg{};
    Dword mask{0xf};
    Dword rw_mask{0};
};

void append_u32(std::vector<std::byte>& dst, Dword v) {
    const auto base = dst.size();
    dst.resize(base + 4);
    std::memcpy(dst.data() + base, &v, 4);
}

void write_u32(std::vector<std::byte>& dst, std::size_t off, Dword v) {
    std::memcpy(dst.data() + off, &v, 4);
}

std::vector<std::byte> build_sig(const std::vector<SigEntry>& entries) {
    std::vector<std::byte> out;
    append_u32(out, static_cast<Dword>(entries.size()));
    append_u32(out, 8u);
    const std::size_t table_start = out.size();
    out.resize(table_start + entries.size() * 24, std::byte{});
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const auto name_off = static_cast<Dword>(out.size());
        for (char c : e.name) out.push_back(static_cast<std::byte>(c));
        out.push_back(std::byte{0});
        const std::size_t at = table_start + i * 24;
        write_u32(out, at + 0, name_off);
        write_u32(out, at + 4, e.index);
        write_u32(out, at + 8, e.system);
        write_u32(out, at + 12, e.type);
        write_u32(out, at + 16, e.reg);
        write_u32(out, at + 20, (e.mask & 0xfu) | ((e.rw_mask & 0xfu) << 8));
    }
    while (out.size() & 3u) out.push_back(std::byte{0xab});
    return out;
}

std::vector<std::byte> build_shader_chunk(Dword version, const std::vector<Dword>& body) {
    std::vector<std::byte> out;
    append_u32(out, version);
    append_u32(out, static_cast<Dword>(2 + body.size()));
    for (Dword w : body) append_u32(out, w);
    return out;
}

struct Chunk {
    Dword tag{};
    std::vector<std::byte> payload;
};

std::vector<std::byte> build_container(const std::vector<Chunk>& chunks,
                                       std::array<Dword, 4> digest = {0, 0, 0, 0}) {
    std::vector<std::byte> out;
    append_u32(out, kTagDxbc);
    for (Dword d : digest) append_u32(out, d);
    append_u32(out, 1u);
    append_u32(out, 0u); // size patched below
    append_u32(out, static_cast<Dword>(chunks.size()));
    const std::size_t offsets_pos = out.size();
    for (std::size_t i = 0; i < chunks.size(); ++i) append_u32(out, 0u);
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        while (out.size() & 3u) out.push_back(std::byte{0});
        write_u32(out, offsets_pos + i * 4, static_cast<Dword>(out.size()));
        append_u32(out, chunks[i].tag);
        append_u32(out, static_cast<Dword>(chunks[i].payload.size()));
        out.insert(out.end(), chunks[i].payload.begin(), chunks[i].payload.end());
    }
    write_u32(out, 24, static_cast<Dword>(out.size()));
    return out;
}

std::vector<std::byte> build_simple(const std::vector<SigEntry>& inputs,
                                    const std::vector<SigEntry>& outputs,
                                    Dword shader_tag, Dword version,
                                    const std::vector<Dword>& body,
                                    std::array<Dword, 4> digest = {0, 0, 0, 0}) {
    return build_container({
        {kTagIsgn, build_sig(inputs)},
        {kTagOsgn, build_sig(outputs)},
        {shader_tag, build_shader_chunk(version, body)},
    }, digest);
}

// Verifier test helpers (function pointers suitable for dxbc::ContainerVerifier).
int g_verifier_calls = 0;
std::size_t g_last_verified_size = 0;
bool g_verifier_result = false;

bool recording_verifier(std::span<const std::byte> bytes) {
    ++g_verifier_calls;
    g_last_verified_size = bytes.size();
    return g_verifier_result;
}

bool always_accept_verifier(std::span<const std::byte>) {
    ++g_verifier_calls;
    return true;
}

bool always_reject_verifier(std::span<const std::byte>) {
    ++g_verifier_calls;
    return false;
}

void test_baseline_and_container_bounds() {
    // Matches graphics_tests.cpp::shader_checks() verbatim.
    const std::array<Dword, 44> valid{
        0x43425844,0,0,0,0,1,176,3,44,60,112,
        0x4e475349,8,0,8,
        0x4e47534f,44,1,8,32,0,64,3,0,15,0x545f5653,0x65677261,0x74,
        0x52444853,56,0x40,14,0x03000065,0x1020f2,0,
        0x08000036,0x1020f2,0,0x4002,0x3f800000,0,0,0x3f800000,0x0100003e
    };
    const auto input = std::as_bytes(std::span(valid));
    using enum dxbc::Stage;
    auto parsed = dxbc::translate(input, Pixel);
    CHECK(parsed && parsed->inputs.empty() && parsed->outputs.size() == 1 &&
          parsed->outputs.front().name == "SV_TARGET", "baseline unsigned pixel shader");
    CHECK(!dxbc::translate(input, Vertex), "pixel program rejected as vertex");
    CHECK(!dxbc::translate(input, Compute), "pixel program rejected as compute");
    for (unsigned length = 0; length < input.size(); ++length)
        CHECK(!dxbc::translate(input.first(length), Pixel), "truncated container rejected");

    constexpr std::pair<unsigned, Dword> invalid_fields[]{
        {6, UINT32_MAX}, {8, 0}, {9, 44}, {10, UINT32_MAX}, {16, UINT32_MAX}, {19, 44},
        {23, 8}, {24, 0x1000f}, {31, 15}, {32, 0x03001065}, {33, 0x1020e2},
        {35, 0x080007ff}, {35, 0x07000036}, {37, UINT32_MAX}, {38, 0x4001}, {43, 0}
    };
    for (auto [index, word] : invalid_fields) {
        auto changed = valid;
        changed[index] = word;
        CHECK(!dxbc::translate(std::as_bytes(std::span(changed)), Pixel), "invalid field rejected");
    }

    // Optional RDEF and STAT chunks are accepted; unknown/unsupported chunks (SFI0, SDBG) are rejected.
    const std::vector<Dword> minimal_ps{
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x4001u, 0x3f800000u,
        0x0100003eu
    };
    const std::vector<SigEntry> target_out{{"SV_Target", 0, 0, 3, 0, 0xf, 0}};
    auto with_meta = build_container({
        {kTagRdef, std::vector<std::byte>(16, std::byte{})},
        {kTagIsgn, build_sig({})},
        {kTagOsgn, build_sig(target_out)},
        {kTagShdr, build_shader_chunk(0x40u, minimal_ps)},
        {kTagStat, std::vector<std::byte>(16, std::byte{})},
    });
    CHECK(dxbc::translate(with_meta, Pixel).has_value(), "RDEF + STAT accepted");

    for (Dword bad_tag : {kTagSfi0, kTagSdbg, 0x396e6f41u /* Aon9 */}) {
        auto bad_chunk = build_container({
            {kTagIsgn, build_sig({})},
            {kTagOsgn, build_sig(target_out)},
            {kTagShdr, build_shader_chunk(0x40u, minimal_ps)},
            {bad_tag, std::vector<std::byte>(8, std::byte{})},
        });
        CHECK(!dxbc::translate(bad_chunk, Pixel).has_value(), "unsupported chunk tag rejected");
    }

    // Duplicate chunk tags, trailing bytes, and unaligned offsets must be rejected.
    auto dup_stat = build_container({
        {kTagIsgn, build_sig({})},
        {kTagOsgn, build_sig(target_out)},
        {kTagShdr, build_shader_chunk(0x40u, minimal_ps)},
        {kTagStat, std::vector<std::byte>(8, std::byte{})},
        {kTagStat, std::vector<std::byte>(8, std::byte{})},
    });
    CHECK(!dxbc::translate(dup_stat, Pixel).has_value(), "duplicate STAT chunk rejected");

    auto trailing = build_simple({}, target_out, kTagShdr, 0x40u, minimal_ps);
    trailing.push_back(std::byte{0});
    trailing.push_back(std::byte{0});
    trailing.push_back(std::byte{0});
    trailing.push_back(std::byte{0});
    write_u32(trailing, 24, static_cast<Dword>(trailing.size()));
    CHECK(!dxbc::translate(trailing, Pixel).has_value(), "trailing bytes past last chunk rejected");
}

void test_checksum_integrity_and_verifier_contract() {
    using enum dxbc::Stage;
    CHECK(dxbc::container_verifier() == nullptr, "default container verifier must be null");

    const std::vector<SigEntry> target_out{{"SV_Target", 0, 0, 3, 0, 0xf, 0}};
    const std::vector<Dword> minimal_ps{
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x4001u, 0x3f800000u,
        0x0100003eu
    };
    const auto unsigned_blob = build_simple({}, target_out, kTagShdr, 0x40u, minimal_ps);

    // Unsigned (zero-digest) containers work with or without a verifier and never call the verifier.
    g_verifier_calls = 0;
    CHECK(dxbc::translate(unsigned_blob, Pixel).has_value(), "unsigned accepted with default verifier");
    CHECK(dxbc::translate(unsigned_blob, Pixel, &always_reject_verifier).has_value(),
          "unsigned accepted directly without invoking verifier");
    CHECK(g_verifier_calls == 0, "verifier not invoked for unsigned container");

    // Non-zero digest in ANY of the 4 digest dwords MUST be rejected by default.
    for (std::size_t word = 0; word < 4; ++word) {
        std::array<Dword, 4> digest{};
        digest[word] = 0x12345678u + static_cast<Dword>(word);
        const auto signed_blob = build_simple({}, target_out, kTagShdr, 0x40u, minimal_ps, digest);
        CHECK(!dxbc::translate(signed_blob, Pixel).has_value(),
              "non-zero digest rejected when no verifier is registered");
        CHECK(!dxbc::translate(signed_blob, Pixel, nullptr).has_value(),
              "non-zero digest rejected with explicit null verifier");

        g_verifier_calls = 0;
        g_verifier_result = false;
        CHECK(!dxbc::translate(signed_blob, Pixel, &recording_verifier).has_value(),
              "non-zero digest rejected when verifier returns false");
        CHECK(g_verifier_calls == 1 && g_last_verified_size == signed_blob.size(),
              "verifier invoked once with exact container span");

        g_verifier_calls = 0;
        g_verifier_result = true;
        CHECK(dxbc::translate(signed_blob, Pixel, &recording_verifier).has_value(),
              "non-zero digest accepted when verifier returns true");
        CHECK(g_verifier_calls == 1, "verifier invoked once on acceptance");
    }

    // Even an always-accept verifier MUST NOT bypass structural/bounds/tag checks,
    // and malformed headers/chunks fail BEFORE calling the verifier.
    const std::array<Dword, 4> nonzero{0xdeadbeefu, 1u, 2u, 3u};
    auto bad_chunk_signed = build_container({
        {kTagIsgn, build_sig({})},
        {kTagOsgn, build_sig(target_out)},
        {kTagShdr, build_shader_chunk(0x40u, minimal_ps)},
        {kTagSfi0, std::vector<std::byte>(8, std::byte{})},
    }, nonzero);
    g_verifier_calls = 0;
    CHECK(!dxbc::translate(bad_chunk_signed, Pixel, &always_accept_verifier).has_value(),
          "verifier cannot bypass unsupported chunk check");
    CHECK(g_verifier_calls == 0, "structural failure rejects before calling verifier");

    auto bad_size_signed = build_simple({}, target_out, kTagShdr, 0x40u, minimal_ps, nonzero);
    write_u32(bad_size_signed, 24, static_cast<Dword>(bad_size_signed.size() + 4));
    g_verifier_calls = 0;
    CHECK(!dxbc::translate(bad_size_signed, Pixel, &always_accept_verifier).has_value(),
          "verifier cannot bypass container size check");
    CHECK(g_verifier_calls == 0, "size mismatch rejects before calling verifier");

    // Process-wide verifier registration and explicit-null override.
    const auto signed_blob = build_simple({}, target_out, kTagShdr, 0x40u, minimal_ps, nonzero);
    CHECK(dxbc::set_container_verifier(&always_accept_verifier) == nullptr,
          "set_container_verifier returns previous null");
    CHECK(dxbc::container_verifier() == &always_accept_verifier, "container_verifier reflects registration");
    g_verifier_calls = 0;
    CHECK(dxbc::translate(signed_blob, Pixel).has_value(),
          "2-arg translate uses registered verifier");
    CHECK(g_verifier_calls == 1, "registered verifier called once");
    CHECK(!dxbc::translate(signed_blob, Pixel, nullptr).has_value(),
          "explicit null verifier overrides registered verifier and rejects non-zero digest");
    CHECK(dxbc::set_container_verifier(&always_reject_verifier) == &always_accept_verifier,
          "set_container_verifier returns previous verifier");
    CHECK(!dxbc::translate(signed_blob, Pixel).has_value(),
          "registered rejecting verifier rejects non-zero digest");
    CHECK(dxbc::set_container_verifier(nullptr) == &always_reject_verifier,
          "restoring null verifier returns previous");
    CHECK(dxbc::container_verifier() == nullptr, "verifier cleared back to null");
    CHECK(!dxbc::translate(signed_blob, Pixel).has_value(),
          "non-zero digest rejected again after clearing verifier");
}

void test_alternate_operand_encodings() {
    using enum dxbc::Stage;
    const std::vector<SigEntry> ps_in{{"TEXCOORD", 0, 0, 3, 1, 0x3, 0x3}};
    const std::vector<SigEntry> ps_out{{"SV_Target", 0, 0, 3, 0, 0xf, 0}};

    // 1. dcl_resource (t#), dcl_sampler (s#), sample s# with 0-comp and 1-comp encodings.
    for (Dword res_tok : {0x107000u, 0x107001u}) {
        for (Dword smp_dcl : {0x106000u, 0x106001u}) {
            for (Dword smp_use : {0x106000u, 0x106001u}) {
                const auto blob = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
                    0x0300005au, smp_dcl, 0u,
                    0x04001858u, res_tok, 0u, 0x5555u,
                    0x03001062u, 0x101032u, 1u,
                    0x03000065u, 0x1020f2u, 0u,
                    0x09000045u, 0x1020f2u, 0u, 0x101046u, 1u, 0x107e46u, 0u, smp_use, 0u,
                    0x0100003eu
                });
                auto p = dxbc::translate(blob, Pixel);
                CHECK(p && p->textures == 1 && p->samplers == 1,
                      "0-comp / 1-comp resource & sampler operand accepted");
            }
        }
    }

    // Negative: 4-comp (dim=2), reserved (dim=3), dirty bits [11:2], extended bit on non-vector operands.
    for (Dword bad_res : {0x107002u, 0x107003u, 0x107010u, 0x107011u, 0x107006u, 0x10700au, 0x80107000u}) {
        const auto blob = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x0300005au, 0x106000u, 0u,
            0x04001858u, bad_res, 0u, 0x5555u,
            0x03001062u, 0x101032u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x09000045u, 0x1020f2u, 0u, 0x101046u, 1u, 0x107e46u, 0u, 0x106000u, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(blob, Pixel).has_value(), "invalid dcl_resource operand rejected");
    }
    for (Dword bad_smp : {0x106002u, 0x106003u, 0x10600au, 0x106010u, 0x80106000u}) {
        const auto dcl_bad = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x0300005au, bad_smp, 0u,
            0x04001858u, 0x107000u, 0u, 0x5555u,
            0x03001062u, 0x101032u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x09000045u, 0x1020f2u, 0u, 0x101046u, 1u, 0x107e46u, 0u, 0x106000u, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(dcl_bad, Pixel).has_value(), "invalid dcl_sampler operand rejected");
        const auto use_bad = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x0300005au, 0x106000u, 0u,
            0x04001858u, 0x107000u, 0u, 0x5555u,
            0x03001062u, 0x101032u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x09000045u, 0x1020f2u, 0u, 0x101046u, 1u, 0x107e46u, 0u, bad_smp, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(use_bad, Pixel).has_value(), "invalid sample sampler operand rejected");
    }

    // 2. dcl_constantbuffer MUST NOT accept dim-flex bit 0 (0x208e47) or 0-comp (0x208000).
    const auto cb_ok = build_simple({}, ps_out, kTagShdr, 0x40u, {
        0x04000059u, 0x208e46u, 0u, 1u,
        0x03000065u, 0x1020f2u, 0u,
        0x06000036u, 0x1020f2u, 0u, 0x208e46u, 0u, 0u,
        0x0100003eu
    });
    CHECK(dxbc::translate(cb_ok, Pixel).has_value(), "valid dcl_constantbuffer accepted");
    for (Dword bad_cb : {0x208e47u, 0x208000u, 0x208001u}) {
        const auto cb_bad = build_simple({}, ps_out, kTagShdr, 0x40u, {
            0x04000059u, bad_cb, 0u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x06000036u, 0x1020f2u, 0u, 0x208e46u, 0u, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(cb_bad, Pixel).has_value(), "invalid dcl_constantbuffer operand rejected");
    }

    // 3. sample_c_lz: accept t#.x (0x10700a), t#.xxxx (0x107006), t#.xyzw (0x107e46); reject .y / .yyyy / .zyxw.
    for (Dword ok_cmp : {0x10700au, 0x107006u, 0x107e46u}) {
        const auto cmp_ok = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x0300085au, 0x106000u, 0u,
            0x04001858u, 0x107001u, 0u, 0x5555u,
            0x03001062u, 0x101032u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x0b000047u, 0x1020f2u, 0u, 0x101046u, 1u, ok_cmp, 0u, 0x106000u, 0u, 0x4001u, 0x3f000000u,
            0x0100003eu
        });
        auto p = dxbc::translate(cmp_ok, Pixel);
        CHECK(p && p->comparison_textures == 1 && p->comparison_samplers == 1,
              "valid sample_c_lz resource operand accepted");
    }
    for (Dword bad_cmp : {0x10701au, 0x107556u, 0x1071e6u, 0x107000u}) {
        const auto cmp_bad = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x0300085au, 0x106000u, 0u,
            0x04001858u, 0x107000u, 0u, 0x5555u,
            0x03001062u, 0x101032u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x0b000047u, 0x1020f2u, 0u, 0x101046u, 1u, bad_cmp, 0u, 0x106000u, 0u, 0x4001u, 0x3f000000u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(cmp_bad, Pixel).has_value(), "invalid sample_c_lz channel rejected");
    }

    // 4. Compute UAV / TGSM / vThreadIDInGroupFlattened encodings.
    for (Dword uav_tok : {0x11e000u, 0x11e001u}) {
        const auto cs_uav = build_simple({}, {}, kTagShex, 0x50050u, {
            0x0400009bu, 4u, 4u, 1u,
            0x0400189cu, uav_tok, 0u, 0x5555u,
            0x0200005fu, 0x20032u,
            0x090000a4u, 0x11e0f2u, 0u, 0x20046u, 0x4002u, 0x3f800000u, 0u, 0u, 0x3f800000u,
            0x0100003eu
        });
        auto p = dxbc::translate(cs_uav, Compute);
        CHECK(p && p->model5 && p->stores == 1, "dcl_uav_typed 0-comp/1-comp accepted");
    }
    // store_uav_typed dest MUST remain exact 0x11e0f2 (reject 0x11e0f3).
    const auto cs_bad_store = build_simple({}, {}, kTagShex, 0x50050u, {
        0x0400009bu, 4u, 4u, 1u,
        0x0400189cu, 0x11e000u, 0u, 0x5555u,
        0x0200005fu, 0x20032u,
        0x090000a4u, 0x11e0f3u, 0u, 0x20046u, 0x4002u, 0x3f800000u, 0u, 0u, 0x3f800000u,
        0x0100003eu
    });
    CHECK(!dxbc::translate(cs_bad_store, Compute).has_value(), "store_uav_typed 0x11e0f3 rejected");

    // vThreadIDInGroupFlattened: 0x24000 / 0x24001 in dcl, and 0x24000 / 0x24001 / 0x2400a / 0x24006 in use;
    // atomic_iadd target 0x11e000 / 0x11e001 and TGSM 0x11f000 / 0x11f001.
    for (Dword gi_dcl : {0x24000u, 0x24001u}) {
        for (Dword gi_use : {0x24000u, 0x24001u, 0x2400au, 0x24006u}) {
            for (Dword uav_tok : {0x11e000u, 0x11e001u}) {
                const auto cs_gi = build_simple({}, {}, kTagShex, 0x50050u, {
                    0x0400009bu, 4u, 1u, 1u,
                    0x0300009du, uav_tok, 0u,
                    0x0200005fu, gi_dcl,
                    0x02000068u, 1u,
                    0x06000029u, 0x100012u, 0u, gi_use, 0x4001u, 2u, // ishl r0.x, gi, 2
                    0x070000adu, uav_tok, 0u, 0x10000au, 0u, 0x4001u, 1u, // atomic_iadd u0, r0.x, 1
                    0x0100003eu
                });
                auto p = dxbc::translate(cs_gi, Compute);
                CHECK(p && p->buffer_outputs[0].used &&
                      p->msl.find("tm_flat [[thread_index_in_threadgroup]]") != std::string::npos,
                      "vThreadIDInGroupFlattened + atomic_iadd alternate encodings accepted");
            }
        }
    }
    // Negative vThreadIDInGroupFlattened encodings: bad dcl dim, invalid lane .y, undeclared use, bad atomic kind.
    for (Dword bad_gi_dcl : {0x24002u, 0x24003u, 0x24010u, 0x24011u}) {
        const auto bad = build_simple({}, {}, kTagShex, 0x50050u, {
            0x0400009bu, 4u, 1u, 1u,
            0x0300009du, 0x11e000u, 0u,
            0x0200005fu, bad_gi_dcl,
            0x070000a6u, 0x11e012u, 0u, 0x4001u, 0u, 0x4001u, 1u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(bad, Compute).has_value(), "invalid vThreadIDInGroupFlattened dcl rejected");
    }
    for (Dword bad_gi_use : {0x2401au, 0x24556u, 0x24e46u, 0x24002u, 0x24003u}) {
        // Dest writes .xy so 0x24e46 fails lane .y availability, while .y/.yyyy fail immediately.
        const auto bad = build_simple({}, {}, kTagShex, 0x50050u, {
            0x0400009bu, 4u, 1u, 1u,
            0x0300009du, 0x11e000u, 0u,
            0x0200005fu, 0x24000u,
            0x02000068u, 1u,
            0x04000036u, 0x100032u, 0u, bad_gi_use,
            0x070000a6u, 0x11e012u, 0u, 0x4001u, 0u, 0x10000au, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(bad, Compute).has_value(), "invalid vThreadIDInGroupFlattened lane/encoding rejected");
    }
    const auto undecl_gi = build_simple({}, {}, kTagShex, 0x50050u, {
        0x0400009bu, 4u, 1u, 1u,
        0x0300009du, 0x11e000u, 0u,
        0x02000068u, 1u,
        0x04000036u, 0x100012u, 0u, 0x2400au,
        0x070000a6u, 0x11e012u, 0u, 0x4001u, 0u, 0x10000au, 0u,
        0x0100003eu
    });
    CHECK(!dxbc::translate(undecl_gi, Compute).has_value(), "undeclared vThreadIDInGroupFlattened rejected");
    for (Dword bad_atomic_kind : {0x11e002u, 0x11e003u, 0x11f002u, 0x107000u, 0x107001u}) {
        const auto bad = build_simple({}, {}, kTagShex, 0x50050u, {
            0x0400009bu, 4u, 1u, 1u,
            0x0300009du, 0x11e000u, 0u,
            0x070000adu, bad_atomic_kind, 0u, 0x4001u, 0u, 0x4001u, 1u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(bad, Compute).has_value(), "invalid atomic target operand rejected");
    }
}

void test_unused_isgn_inputs_and_declarations() {
    using enum dxbc::Stage;
    const std::vector<SigEntry> imgui_ps_in{
        {"SV_POSITION", 0, 1, 3, 0, 0xf, 0x0},
        {"COLOR", 0, 0, 3, 1, 0xf, 0xf},
        {"TEXCOORD", 0, 0, 3, 2, 0x3, 0x3},
    };
    const std::vector<SigEntry> ps_out{{"SV_Target", 0, 0, 3, 0, 0xf, 0}};

    // 1. ImGui-style PS: v0 (SV_POSITION) in ISGN but not declared in SHDR.
    const auto imgui_ps = build_simple(imgui_ps_in, ps_out, kTagShdr, 0x40u, {
        0x02000068u, 1u,
        0x0300005au, 0x106000u, 0u,
        0x04001858u, 0x107001u, 0u, 0x5555u,
        0x03000065u, 0x1020f2u, 0u,
        0x03001062u, 0x1010f2u, 1u,
        0x03001062u, 0x101032u, 2u,
        0x09000045u, 0x1000f2u, 0u, 0x101046u, 2u, 0x107e46u, 0u, 0x106000u, 0u,
        0x07000038u, 0x1020f2u, 0u, 0x101e46u, 1u, 0x100e46u, 0u,
        0x0100003eu
    });
    auto p = dxbc::translate(imgui_ps, Pixel);
    CHECK(p.has_value(), "ImGui-style PS with unused SV_POSITION accepted");
    CHECK(p->inputs.size() == 3 && p->inputs[0].name == "SV_POSITION" &&
          p->inputs[1].name == "COLOR" && p->inputs[2].name == "TEXCOORD",
          "program.inputs preserves full ISGN for VS->PS varying matching");
    CHECK(p->msl.find("float4 v0 [[position]];") != std::string::npos &&
          p->msl.find("float4 v1 [[user(locn1)]];") != std::string::npos &&
          p->msl.find("float4 v2 [[user(locn2)]];") != std::string::npos &&
          p->msl.find("src.v0") == std::string::npos,
          "MSL Inputs struct matches VS Outputs without referencing undeclared v0");

    // 2. PS with unused user varying (v2 TEXCOORD0 unused) and PS with zero declared inputs.
    const auto unused_user_ps = build_simple(imgui_ps_in, ps_out, kTagShdr, 0x40u, {
        0x03001062u, 0x1010f2u, 1u,
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x101e46u, 1u,
        0x0100003eu
    });
    CHECK(dxbc::translate(unused_user_ps, Pixel).has_value(), "unused PS user varying accepted");

    const auto no_dcl_in_ps = build_simple({{"SV_POSITION", 0, 1, 3, 0, 0xf, 0xf}}, ps_out, kTagShdr, 0x40u, {
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x4001u, 0x3f800000u,
        0x0100003eu
    });
    CHECK(dxbc::translate(no_dcl_in_ps, Pixel).has_value(), "PS with only unused SV_POSITION accepted");

    // 3. PS using SV_POSITION: both linearNoPerspective (ctl=4, FXC) and linear (ctl=2, vkd3d-shader 2.2) accepted.
    for (Dword ctl : {4u, 2u}) {
        const auto pos_ps = build_simple({{"SV_POSITION", 0, 1, 3, 0, 0xf, 0x3}}, ps_out, kTagShdr, 0x40u, {
            0x04000064u | (ctl << 11), 0x101032u, 0u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x05000036u, 0x1020f2u, 0u, 0x101046u, 0u, // mov o0, v0.xyxx
            0x0100003eu
        });
        CHECK(dxbc::translate(pos_ps, Pixel).has_value(), "PS dcl_input_ps_siv SV_POSITION ctl=4/2 accepted");
    }
    for (Dword bad_ctl : {0u, 1u, 3u, 5u, 6u, 7u}) {
        const auto bad_pos_ps = build_simple({{"SV_POSITION", 0, 1, 3, 0, 0xf, 0x3}}, ps_out, kTagShdr, 0x40u, {
            0x04000064u | (bad_ctl << 11), 0x101032u, 0u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x05000036u, 0x1020f2u, 0u, 0x101046u, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(bad_pos_ps, Pixel).has_value(), "invalid SV_POSITION interpolation mode rejected");
    }
    // User PS input MUST still require linear (ctl=2), rejecting constant(1) and noperspective(4).
    for (Dword bad_user_ctl : {0u, 1u, 3u, 4u}) {
        const auto bad_user = build_simple({{"COLOR", 0, 0, 3, 0, 0xf, 0xf}}, ps_out, kTagShdr, 0x40u, {
            0x03000062u | (bad_user_ctl << 11), 0x1010f2u, 0u,
            0x03000065u, 0x1020f2u, 0u,
            0x05000036u, 0x1020f2u, 0u, 0x101e46u, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(bad_user, Pixel).has_value(), "unsupported user PS interpolation mode rejected");
    }

    // 4. VS with unused user input or unused SV_VertexID in ISGN.
    const std::vector<SigEntry> vs_out{{"SV_POSITION", 0, 1, 3, 0, 0xf, 0}};
    const auto vs_unused_user = build_simple(
        {{"POSITION", 0, 0, 3, 0, 0xf, 0xf}, {"COLOR", 0, 0, 3, 1, 0xf, 0x0}},
        vs_out, kTagShdr, 0x10040u, {
            0x0300005fu, 0x1010f2u, 0u,
            0x04000067u, 0x1020f2u, 0u, 1u,
            0x05000036u, 0x1020f2u, 0u, 0x101e46u, 0u,
            0x0100003eu
        });
    auto vs_p = dxbc::translate(vs_unused_user, Vertex);
    CHECK(vs_p && vs_p->inputs.size() == 2, "VS with unused user input keeps full IA signature");

    // 5. NEGATIVE: Reading an undeclared ISGN input MUST be rejected!
    const auto read_undecl_ps = build_simple(imgui_ps_in, ps_out, kTagShdr, 0x40u, {
        0x03001062u, 0x1010f2u, 1u,
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x101e46u, 0u, // reads undeclared v0!
        0x0100003eu
    });
    CHECK(!dxbc::translate(read_undecl_ps, Pixel).has_value(), "reading undeclared PS ISGN input rejected");

    const auto read_undecl_vs = build_simple(
        {{"POSITION", 0, 0, 3, 0, 0xf, 0xf}, {"COLOR", 0, 0, 3, 1, 0xf, 0x0}},
        vs_out, kTagShdr, 0x10040u, {
            0x0300005fu, 0x1010f2u, 0u,
            0x04000067u, 0x1020f2u, 0u, 1u,
            0x05000036u, 0x1020f2u, 0u, 0x101e46u, 1u, // reads undeclared v1!
            0x0100003eu
        });
    CHECK(!dxbc::translate(read_undecl_vs, Vertex).has_value(), "reading undeclared VS ISGN input rejected");

    // 6. NEGATIVE: Declaring an input NOT in ISGN, reading undeclared lane, missing dcl_output, late dcl_input.
    const auto dcl_not_in_isgn = build_simple({{"COLOR", 0, 0, 3, 1, 0xf, 0xf}}, ps_out, kTagShdr, 0x40u, {
        0x03001062u, 0x1010f2u, 1u,
        0x03001062u, 0x1010f2u, 2u, // reg 2 not in ISGN!
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x101e46u, 1u,
        0x0100003eu
    });
    CHECK(!dxbc::translate(dcl_not_in_isgn, Pixel).has_value(), "dcl_input not in ISGN rejected");

    const auto read_narrow_lane = build_simple({{"SV_POSITION", 0, 1, 3, 0, 0xf, 0x3}}, ps_out, kTagShdr, 0x40u, {
        0x04002064u, 0x101032u, 0u, 1u, // only .xy declared
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x101aa6u, 0u, // reads .zzzz (undeclared!)
        0x0100003eu
    });
    CHECK(!dxbc::translate(read_narrow_lane, Pixel).has_value(), "reading undeclared lane of partial dcl_input rejected");

    const auto missing_dcl_out = build_simple({}, ps_out, kTagShdr, 0x40u, {
        0x05000036u, 0x1020f2u, 0u, 0x4001u, 0x3f800000u,
        0x0100003eu
    });
    CHECK(!dxbc::translate(missing_dcl_out, Pixel).has_value(), "missing dcl_output rejected");

    const auto late_dcl_in = build_simple({{"COLOR", 0, 0, 3, 1, 0xf, 0xf}}, ps_out, kTagShdr, 0x40u, {
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x4001u, 0x3f800000u,
        0x03001062u, 0x1010f2u, 1u, // after body instruction!
        0x0100003eu
    });
    CHECK(!dxbc::translate(late_dcl_in, Pixel).has_value(), "dcl_input after body instruction rejected");
}

void test_replicated_scalar_swizzles() {
    using enum dxbc::Stage;
    const std::vector<SigEntry> ps_in{
        {"SV_POSITION", 0, 1, 3, 0, 0xf, 0x0},
        {"COLOR", 0, 0, 3, 1, 0xf, 0xf},
        {"TEXCOORD", 0, 0, 3, 2, 0x3, 0x3},
    };
    const std::vector<SigEntry> ps_out{{"SV_Target", 0, 0, 3, 0, 0xf, 0}};

    // 1. discard_nz with replicated swizzles for all 4 lanes (.xxxx, .yyyy, .zzzz, .wwww).
    constexpr std::array<std::pair<Dword, const char*>, 4> lanes{{
        {0x100006u, "as_type<uint>(r0.x) != 0u"},
        {0x100556u, "as_type<uint>(r0.y) != 0u"},
        {0x100aa6u, "as_type<uint>(r0.z) != 0u"},
        {0x100ff6u, "as_type<uint>(r0.w) != 0u"},
    }};
    for (auto [tok, expected_msl] : lanes) {
        const auto blob = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x02000068u, 1u,
            0x03001062u, 0x1010f2u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x05000036u, 0x1000f2u, 0u, 0x101e46u, 1u,
            0x0304000du, tok, 0u, // discard_nz r0.<lane*4>
            0x05000036u, 0x1020f2u, 0u, 0x100e46u, 0u,
            0x0100003eu
        });
        auto p = dxbc::translate(blob, Pixel);
        CHECK(p && p->msl.find(expected_msl) != std::string::npos,
              "replicated scalar swizzle in discard_nz lowered to exact scalar lane");
    }

    // 2. if_nz / sample_l LOD (with negated modifier!) / dynamic cbuffer index with replicated swizzles.
    const auto sample_lod_mod = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
        0x02000068u, 1u,
        0x0300005au, 0x106000u, 0u,
        0x04001858u, 0x107001u, 0u, 0x5555u,
        0x03001062u, 0x1010f2u, 1u,
        0x03001062u, 0x101032u, 2u,
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1000f2u, 0u, 0x101e46u, 1u,
        0x0304001fu, 0x100556u, 0u, // if_nz r0.yyyy
            0x0c000048u, 0x1020f2u, 0u, 0x101046u, 2u, 0x107e46u, 0u, 0x106000u, 0u,
                0x80100ff6u, 0x41u, 0u, // -r0.wwww as scalar LOD
        0x01000012u, // else
            0x05000036u, 0x1020f2u, 0u, 0x100e46u, 0u,
        0x01000015u, // endif
        0x0100003eu
    });
    auto lod_p = dxbc::translate(sample_lod_mod, Pixel);
    CHECK(lod_p &&
          lod_p->msl.find("if (as_type<uint>(r0.y) != 0u)") != std::string::npos &&
          lod_p->msl.find("level((-r0.w))") != std::string::npos,
          "replicated scalar swizzle in if_nz and negated sample_l LOD lowered properly");

    const auto dyn_cb_rep = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
        0x02000068u, 1u,
        0x04000859u, 0x208e46u, 0u, 4u, // dynamicIndexed
        0x03001062u, 0x1010f2u, 1u,
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x100022u, 0u, 0x4001u, 1u, // write r0.y only
        0x07000036u, 0x1020f2u, 0u, 0x4208e46u, 0u, 0x100556u, 0u, // cb0[r0.yyyy]
        0x0100003eu
    });
    auto cb_p = dxbc::translate(dyn_cb_rep, Pixel);
    CHECK(cb_p && cb_p->msl.find("as_type<uint>(r0.y)") != std::string::npos,
          "replicated scalar swizzle in dynamic cbuffer index accepted");

    // 3. NEGATIVE: Non-replicated swizzles MUST be rejected in scalar contexts.
    for (Dword non_rep : {0x100e46u, 0x100406u, 0x100506u, 0x100016u, 0x100156u, 0x1005a6u, 0x100bf6u}) {
        const auto bad_discard = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x02000068u, 1u,
            0x03001062u, 0x1010f2u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x05000036u, 0x1000f2u, 0u, 0x101e46u, 1u,
            0x0304000du, non_rep, 0u,
            0x05000036u, 0x1020f2u, 0u, 0x100e46u, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(bad_discard, Pixel).has_value(),
              "non-replicated swizzle in discard_nz rejected");

        const auto bad_cb_idx = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x02000068u, 1u,
            0x04000859u, 0x208e46u, 0u, 4u,
            0x03001062u, 0x1010f2u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x05000036u, 0x1000f2u, 0u, 0x101e46u, 1u,
            0x07000036u, 0x1020f2u, 0u, 0x4208e46u, 0u, non_rep, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(bad_cb_idx, Pixel).has_value(),
              "non-replicated swizzle in dynamic cbuffer index rejected");
    }

    // 4. NEGATIVE: Uninitialized lane in replicated scalar swizzle MUST be rejected.
    const auto uninit_lane = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
        0x02000068u, 1u,
        0x03001062u, 0x1010f2u, 1u,
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x100012u, 0u, 0x4001u, 1u, // only r0.x initialized
        0x0304000du, 0x100556u, 0u, // reads uninitialized r0.yyyy!
        0x05000036u, 0x1020f2u, 0u, 0x101e46u, 1u,
        0x0100003eu
    });
    CHECK(!dxbc::translate(uninit_lane, Pixel).has_value(),
          "uninitialized lane via replicated scalar swizzle rejected");

    // 5. NEGATIVE: Dirty upper bits on SELECT_1_COMPONENT and disallowed modifier on discard_nz.
    for (Dword dirty_select : {0x10004au, 0x10008au, 0x100f0au}) {
        const auto bad = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
            0x02000068u, 1u,
            0x03001062u, 0x1010f2u, 1u,
            0x03000065u, 0x1020f2u, 0u,
            0x05000036u, 0x1000f2u, 0u, 0x101e46u, 1u,
            0x0304000du, dirty_select, 0u,
            0x05000036u, 0x1020f2u, 0u, 0x100e46u, 0u,
            0x0100003eu
        });
        CHECK(!dxbc::translate(bad, Pixel).has_value(), "dirty select1 upper bits rejected");
    }
    const auto bad_mod = build_simple(ps_in, ps_out, kTagShdr, 0x40u, {
        0x02000068u, 1u,
        0x03001062u, 0x1010f2u, 1u,
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1000f2u, 0u, 0x101e46u, 1u,
        0x0404000du, 0x80100006u, 0x41u, 0u, // negated modifier forbidden on discard!
        0x05000036u, 0x1020f2u, 0u, 0x100e46u, 0u,
        0x0100003eu
    });
    CHECK(!dxbc::translate(bad_mod, Pixel).has_value(), "modifier on discard condition rejected");
}

void test_shader_chunk_tags_and_models() {
    using enum dxbc::Stage;
    const std::vector<SigEntry> ps_out{{"SV_Target", 0, 0, 3, 0, 0xf, 0}};
    const std::vector<Dword> ps_body{
        0x03000065u, 0x1020f2u, 0u,
        0x05000036u, 0x1020f2u, 0u, 0x4001u, 0x3f800000u,
        0x0100003eu
    };
    const std::vector<SigEntry> vs_in{{"POSITION", 0, 0, 3, 0, 0xf, 0xf}};
    const std::vector<SigEntry> vs_out{{"SV_POSITION", 0, 1, 3, 0, 0xf, 0}};
    const std::vector<Dword> vs_body{
        0x0300005fu, 0x1010f2u, 0u,
        0x04000067u, 0x1020f2u, 0u, 1u,
        0x05000036u, 0x1020f2u, 0u, 0x101e46u, 0u,
        0x0100003eu
    };
    const std::vector<Dword> cs_body{
        0x0400009bu, 8u, 1u, 1u,
        0x0300009du, 0x11e001u, 0u,
        0x070000a6u, 0x11e012u, 0u, 0x4001u, 0u, 0x4001u, 1u,
        0x0100003eu
    };

    // Valid SHDR SM 4.0, 4.1, 5.0 and SHEX SM 5.0 for PS/VS.
    for (Dword sm : {0x40u, 0x41u, 0x50u}) {
        auto ps = dxbc::translate(build_simple({}, ps_out, kTagShdr, sm, ps_body), Pixel);
        CHECK(ps && ps->model5 == (sm == 0x50u), "SHDR PS SM4.0/4.1/5.0 accepted with accurate model5");
        auto vs = dxbc::translate(build_simple(vs_in, vs_out, kTagShdr, 0x10000u | sm, vs_body), Vertex);
        CHECK(vs && vs->model5 == (sm == 0x50u), "SHDR VS SM4.0/4.1/5.0 accepted with accurate model5");
    }
    auto ps5_shex = dxbc::translate(build_simple({}, ps_out, kTagShex, 0x50u, ps_body), Pixel);
    CHECK(ps5_shex && ps5_shex->model5, "SHEX PS SM5.0 accepted");
    auto vs5_shex = dxbc::translate(build_simple(vs_in, vs_out, kTagShex, 0x10050u, vs_body), Vertex);
    CHECK(vs5_shex && vs5_shex->model5, "SHEX VS SM5.0 accepted");

    // Compute SM5.0 in BOTH SHDR (vkd3d-shader 2.2) and SHEX (D3DCompile).
    for (Dword tag : {kTagShdr, kTagShex}) {
        auto cs = dxbc::translate(build_simple({}, {}, tag, 0x50050u, cs_body), Compute);
        CHECK(cs && cs->model5 && cs->threads[0] == 8 && cs->buffer_outputs[0].used,
              "CS SM5.0 accepted in both SHDR and SHEX");
    }

    // Negative: SHEX with SM4.0/4.1/5.1, SHDR with SM5.1/3.0, CS with SM4.0/4.1, GS stage.
    for (Dword bad_shex : {0x40u, 0x41u, 0x51u, 0x60u}) {
        CHECK(!dxbc::translate(build_simple({}, ps_out, kTagShex, bad_shex, ps_body), Pixel).has_value(),
              "SHEX non-SM5.0 rejected");
    }
    for (Dword bad_shdr : {0x30u, 0x42u, 0x51u, 0x60u}) {
        CHECK(!dxbc::translate(build_simple({}, ps_out, kTagShdr, bad_shdr, ps_body), Pixel).has_value(),
              "SHDR unsupported SM version rejected");
    }
    for (Dword bad_cs : {0x50040u, 0x50041u, 0x50051u}) {
        CHECK(!dxbc::translate(build_simple({}, {}, kTagShdr, bad_cs, cs_body), Compute).has_value(),
              "CS non-SM5.0 rejected");
    }
    CHECK(!dxbc::translate(build_simple({}, ps_out, kTagShdr, 0x20040u, ps_body), Pixel).has_value(),
          "GS stage token rejected");
}

} // namespace

int main() {
    test_baseline_and_container_bounds();
    test_checksum_integrity_and_verifier_contract();
    test_alternate_operand_encodings();
    test_unused_isgn_inputs_and_declarations();
    test_replicated_scalar_swizzles();
    test_shader_chunk_tags_and_models();
    std::printf("dxbc_tests: all 6 suites passed\n");
    return 0;
}
