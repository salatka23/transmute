#include "win64/media/ds_device.hpp"
#include "win64/media/ds_transform.hpp"
#include "win64/media/vfw.hpp"

#include <algorithm>
#include <cstring>

// The filter around an installable video compressor.
namespace transmute::win64::media::ds {
namespace {

struct Vars { // COMPVARS
    Long size{sizeof(Vars)};
    Dword flags{1}; // ICMF_COMPVARS_VALID
    Va ic{};
    Dword type{vfw::type_video}, handler{};
    Va in{}, out{}, bits{}, previous{};
    Long frame{}, key{}, rate{}, quality{-1}, since_key{}, padding{};
    Va state{};
    Long state_size{}, padding2{};
};
static_assert(sizeof(Vars) == 96);

struct DriverInfo { // ICINFO
    Dword size, type, handler, flags, version, manager;
    std::array<char16_t, 16> name;
    std::array<char16_t, 128> description, driver;
};
static_assert(sizeof(DriverInfo) == 568);
template<std::size_t N> std::u16string until_zero(const std::array<char16_t, N>& text) {
    return {text.begin(), std::ranges::find(text, u'\0')};
}

struct AviCompressor;
extern const Interface compression_type;
struct CompressorOutput : TransformOutput {
    using TransformOutput::TransformOutput;
    std::vector<const Interface*> interfaces() const override {
        return {&pin_type, &quality_type, &passing_seeking_type, &position_type, &compression_type};
    }
    AviCompressor& compressor() const;
    Va SetKeyFrameRate(Context&), KeyFrameRate(Context&), SetQuality(Context&), Quality(Context&), GetInfo(Context&), OverrideKeyFrame(Context&),
        OverrideFrameSize(Context&);
    Va SetPFrames(Context&) { return e_not_impl; }
    Va PFrames(Context&) { return e_not_impl; }
    Va SetWindowSize(Context&) { return e_not_impl; }
    Va WindowSize(Context&) { return e_not_impl; }
};

struct AviCompressor : Transform {
    Dword handler{};
    Va ic{};
    VideoFormat from;
    Long key_rate{-1};
    double quality{-1};
    std::optional<Long> next_key; // a picture the program wants to be complete
    std::optional<Scratch> vars;  // while streaming
    Long frame{};

    AviCompressor() { class_id = class_avi_compressor; }
    void prepare(Context& x) {
        in = add_pin<TransformInput>(x, u"Input");
        out = add_pin<CompressorOutput>(x, u"Output");
    }
    std::vector<const Interface*> interfaces() const override { return {&filter_type, &persist_bag_type}; }
    void closing(Context& x) override {
        vars.reset();
        if (const auto old = std::exchange(ic, 0)) vfw::close(x, old);
        Filter::closing(x);
    }
    Va LoadBag(Context& x) override {
        const auto bag = x.arg(1);
        const auto log = x.arg(2);
        if (!bag) return e_pointer;
        Scratch variant(x, 24);
        x.memory.write(variant, std::array<Va, 3>{8}); // VT_BSTR
        const auto name = x.task_string(u"FccHandler");
        const auto hr = Dword(x.invoke(bag, 3, name, variant, log));
        x.task_free(name);
        if (failed(hr)) return hr;
        const auto text = x.memory.read<Va>(variant + 8);
        const auto code = text ? x.text(text, true) : std::u16string();
        x.system("oleaut32.dll", "VariantClear", variant);
        if (code.size() != 4) return e_fail;
        if (const auto old = std::exchange(ic, 0)) vfw::close(x, old);
        handler = fourcc(char(code[0]), char(code[1]), char(code[2]), char(code[3]));
        return s_ok;
    }
    Va SaveBag(Context& x) override {
        const auto bag = x.arg(1);
        if (!bag) return e_pointer;
        std::u16string code;
        for (int i = 0; i < 4; ++i) code.push_back(char16_t(handler >> 8 * i & 0xff));
        Scratch variant(x, 24);
        const auto name = x.task_string(u"FccHandler"), text = x.task_string(code);
        x.memory.write(variant, std::array<Va, 2>{8, x.system("oleaut32.dll", "SysAllocString", text)});
        const auto hr = Dword(x.invoke(bag, 4, name, variant));
        x.system("oleaut32.dll", "VariantClear", variant);
        x.task_free(name), x.task_free(text);
        return hr;
    }
    bool open(Context& x) {
        if (!ic && handler) ic = vfw::open(x, vfw::type_video, handler, vfw::mode_compress);
        return ic != 0;
    }
    static Scratch header_of(Context& x, const VideoFormat& v) {
        const auto bytes = v.header();
        Scratch s(x, bytes.size());
        x.memory.write(s, bytes.data(), bytes.size());
        return s;
    }

    Dword takes(Context& x, const Format& f) override {
        if (f.major != major_video || f.kind != format_video || !open(x)) return s_false;
        const auto v = VideoFormat::parse(f);
        return v && Long(vfw::send(x, ic, vfw::icm_compress_query, header_of(x, *v), 0)) == vfw::ok ? s_ok : s_false;
    }
    void taken(Context&) override { from = *VideoFormat::parse(in->format); }
    // The one format the driver makes of what is connected.
    std::vector<Format> proposals(Context& x) override {
        if (!open(x)) return {};
        const auto source = header_of(x, from);
        const auto size = Long(vfw::send(x, ic, vfw::icm_compress_get_format, source, 0));
        if (size < 40 || size > 0x10000) return {};
        Scratch made(x, std::size_t(size));
        if (Long(vfw::send(x, ic, vfw::icm_compress_get_format, source, made)) != vfw::ok) return {};
        const auto bytes = read_array<Byte>(x.memory, made, std::size_t(size));
        VideoFormat v;
        v.frame_time = from.frame_time;
        std::memcpy(&v.bitmap, bytes.data(), sizeof v.bitmap);
        v.tail.assign(bytes.begin() + sizeof v.bitmap, bytes.end());
        Format f;
        f.major = major_video, f.sub = media_guid(v.bitmap.compression), f.kind = format_video;
        f.fixed = 0, f.temporal = 1, f.sample_size = 0;
        f.block = v.block();
        return {f};
    }
    Dword makes(Context& x, const Format& f) override {
        const auto list = proposals(x);
        return !list.empty() && f.major == major_video && f.sub == list[0].sub && f.kind == format_video ? s_ok : s_false;
    }
    void buffers(Properties& p) override { p.count = std::max(p.count, Long(1)), p.size = std::max(p.size, largest); }
    Long largest{};

    // Streaming goes through the functions for sequences, which know when to make a complete picture.
    Dword begin(Context& x) override {
        if (!open(x)) return e_unexpected;
        Vars v;
        v.ic = ic, v.handler = handler;
        v.key = key_rate;
        if (v.key < 0) {
            Scratch cell(x, 8);
            x.memory.write(cell, Long{});
            v.key = Long(vfw::send(x, ic, vfw::icm_default_key_rate, cell)) == vfw::ok ? x.memory.read<Long>(cell) : 15;
        }
        if (quality >= 0) v.quality = Long(std::min(quality, 1.0) * 10000);
        vars.emplace(x, sizeof v);
        x.memory.write(*vars, v);
        frame = 0;
        if (!Dword(x.system("msvfw32.dll", "ICSeqCompressFrameStart", *vars, header_of(x, from)))) return vars.reset(), e_fail;
        return s_ok;
    }
    void end(Context& x) override {
        if (vars) x.system("msvfw32.dll", "ICSeqCompressFrameEnd", *vars);
        vars.reset();
    }
    Dword receive(Context& x, SampleInfo& info) override {
        if (!vars) return e_unexpected;
        if (next_key && *next_key == frame) {
            auto v = x.memory.read<Vars>(*vars);
            v.since_key = std::max(v.key, Long(1)), v.key = std::max(v.key, Long(1));
            x.memory.write(*vars, v);
            next_key.reset();
        }
        Scratch cells(x, 16);
        x.memory.write(cells, std::array<Dword, 2>{0, info.size});
        const auto bits = x.system("msvfw32.dll", "ICSeqCompressFrame", *vars, 0, info.data, cells, cells + 4);
        if (!bits) return e_fail;
        ++frame;
        const auto [key, size] = x.memory.read<std::array<Dword, 2>>(cells);
        SampleInfo o;
        o.start = info.start, o.stop = info.stop;
        o.sync = key, o.gap = info.gap, o.preroll = info.preroll;
        Ptr sample;
        Va data{};
        Dword room{};
        if (const auto hr = fresh(x, sample, data, room); failed(hr)) return hr;
        if (size > room) return e_overflow;
        const auto packed = read_array<Byte>(x.memory, bits, size);
        x.memory.write(data, packed.data(), packed.size());
        x.invoke(sample.get(), 12, size);
        describe_sample(x, sample.get(), o);
        return out->deliver(x, sample.get());
    }
};
AviCompressor& CompressorOutput::compressor() const { return static_cast<AviCompressor&>(filter()); }

Va CompressorOutput::SetKeyFrameRate(Context& x) { return compressor().key_rate = x.i32(1), s_ok; }
Va CompressorOutput::KeyFrameRate(Context& x) { return x.put(1, compressor().key_rate) ? s_ok : e_pointer; }
Va CompressorOutput::SetQuality(Context& x) {
    const auto q = x.call.fp<double>(1);
    if (!(q <= 1)) return e_invalid_arg;
    return compressor().quality = q, s_ok;
}
Va CompressorOutput::Quality(Context& x) { return x.put(1, compressor().quality) ? s_ok : e_pointer; }
Va CompressorOutput::OverrideKeyFrame(Context& x) { return compressor().next_key = x.i32(1), s_ok; }
Va CompressorOutput::OverrideFrameSize(Context&) { return e_not_impl; }
Va CompressorOutput::GetInfo(Context& x) {
    auto& c = compressor();
    if (!c.open(x)) return e_unexpected;
    Scratch cells(x, sizeof(DriverInfo) + 16);
    x.memory.write(cells, DriverInfo{});
    x.system("msvfw32.dll", "ICGetInfo", c.ic, cells, sizeof(DriverInfo));
    const auto info = x.memory.read<DriverInfo>(cells);
    const auto put = [&](unsigned to, unsigned size, const std::u16string& text) {
        if (!x.arg(size)) return;
        const auto need = Dword(2 * text.size() + 2);
        if (x.arg(to)) put_text(x.memory, x.arg(to), x.memory.read<Dword>(x.arg(size)) / 2, text, true);
        x.put(size, need);
    };
    put(1, 2, std::u16string());
    put(3, 4, until_zero(info.description));
    const auto number = cells + sizeof(DriverInfo);
    const auto ask = [&](Dword message) {
        x.memory.write(number, Long{-1});
        return Long(vfw::send(x, c.ic, message, number)) == vfw::ok ? x.memory.read<Long>(number) : Long(-1);
    };
    x.put(5, ask(vfw::icm_default_key_rate));
    x.put(6, Long{});
    const auto q = ask(vfw::icm_get_default_quality);
    x.put(7, q < 0 ? -1.0 : double(q) / 10000);
    x.put(8, Dword((info.flags & 1 ? 1 : 0) | (info.flags & 4 ? 4 : 0))); // CompressionCaps_CanQuality, _CanKeyFrame
    return s_ok;
}
constexpr Method compression_methods[] = {
    {"put_KeyFrameRate", bound<CompressorOutput, &CompressorOutput::SetKeyFrameRate>}, {"get_KeyFrameRate", bound<CompressorOutput, &CompressorOutput::KeyFrameRate>},
    {"put_PFramesPerKeyFrame", bound<CompressorOutput, &CompressorOutput::SetPFrames>}, {"get_PFramesPerKeyFrame", bound<CompressorOutput, &CompressorOutput::PFrames>},
    {"put_Quality", bound<CompressorOutput, &CompressorOutput::SetQuality>}, {"get_Quality", bound<CompressorOutput, &CompressorOutput::Quality>},
    {"put_WindowSize", bound<CompressorOutput, &CompressorOutput::SetWindowSize>}, {"get_WindowSize", bound<CompressorOutput, &CompressorOutput::WindowSize>},
    MEDIA_METHOD(CompressorOutput, GetInfo), MEDIA_METHOD(CompressorOutput, OverrideKeyFrame), MEDIA_METHOD(CompressorOutput, OverrideFrameSize)};
constexpr Interface compression_type{"IAMVideoCompression", guid(0xc6e13343, 0x30ac, 0x11d0, {0xa1, 0x8c, 0x00, 0xa0, 0xc9, 0x11, 0x89, 0x56}), nullptr,
                                     compression_methods};

} // namespace

std::span<const Class> ds_compressor_classes() {
    static constexpr Class classes[] = {{class_avi_compressor, [](Context& x) -> std::shared_ptr<Object> {
                                             auto c = x.core.make<AviCompressor>();
                                             c->prepare(x);
                                             return c;
                                         }}};
    return classes;
}

std::vector<CompressorName> video_compressors(Context& x) {
    std::vector<CompressorName> out;
    Scratch info(x, sizeof(DriverInfo));
    for (Dword n = 0; n < 1000; ++n) {
        x.memory.write(info, DriverInfo{});
        x.memory.write(info, Dword(sizeof(DriverInfo)));
        if (!Dword(x.system("msvfw32.dll", "ICInfo", vfw::type_video, n, info))) break;
        const auto handler = x.memory.read<DriverInfo>(info).handler;
        const auto ic = vfw::open(x, vfw::type_video, handler, vfw::mode_query);
        if (!ic) continue;
        x.system("msvfw32.dll", "ICGetInfo", ic, info, sizeof(DriverInfo));
        vfw::close(x, ic);
        CompressorName c;
        for (int i = 0; i < 4; ++i) c.handler.push_back(char16_t(handler >> 8 * i & 0xff));
        c.name = until_zero(x.memory.read<DriverInfo>(info).description);
        if (c.name.empty()) c.name = c.handler;
        if (std::ranges::none_of(out, [&](const auto& o) { return o.handler == c.handler; })) out.push_back(std::move(c));
    }
    return out;
}

} // namespace transmute::win64::media::ds
