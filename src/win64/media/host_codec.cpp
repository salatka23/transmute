#include "win64/media/host_codec.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <VideoToolbox/VideoToolbox.h>

#include <algorithm>

#include "win64/media/audio_toolbox.hpp"
#include "win64/media/video_toolbox.hpp"
#include "win64/runtime/core_foundation.hpp"

namespace transmute::win64::media {
namespace {

template<class T> class Owned { // a Core Foundation reference
    T p_{};
public:
    Owned() = default;
    explicit Owned(T p) : p_(p) {}
    Owned(Owned&& o) noexcept : p_(std::exchange(o.p_, nullptr)) {}
    Owned& operator=(Owned&& o) noexcept { std::swap(p_, o.p_); return *this; }
    ~Owned() { if (p_) CFRelease(p_); }
    T get() const { return p_; }
    T* out() { return &p_; }
    explicit operator bool() const { return p_ != nullptr; }
};

constexpr OSStatus no_more_input = 'more'; // our own code: nothing is wrong, the packet is used up

AudioStreamBasicDescription float_format(Dword rate, Word channels) {
    AudioStreamBasicDescription f{};
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    f.mBytesPerPacket = f.mBytesPerFrame = 4u * channels;
    f.mFramesPerPacket = 1;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel = 32;
    return f;
}

// An MPEG-4 ES descriptor around an AudioSpecificConfig (ISO 14496-1).
std::vector<Byte> es_descriptor(std::span<const Byte> config) {
    std::vector<Byte> out;
    const auto tag = [&](Byte kind, std::size_t size) {
        out.push_back(kind);
        for (const Byte b : {Byte(0x80), Byte(0x80), Byte(0x80), Byte(size)}) out.push_back(b);
    };
    const auto size = std::min<std::size_t>(config.size(), 64);
    tag(3, 3 + 5 + 13 + 5 + size + 5 + 1);
    out.insert(out.end(), {0, 0, 0});
    tag(4, 13 + 5 + size);
    out.insert(out.end(), {0x40, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}); // MPEG-4 audio stream
    tag(5, size);
    out.insert(out.end(), config.begin(), config.begin() + std::ptrdiff_t(size));
    tag(6, 1);
    out.push_back(2);
    return out;
}

} // namespace

// ---- Sound -------------------------------------------------------------

struct SoundDecoder::State {
    AudioConverterRef converter{};
    AudioStreamBasicDescription out{};
    UInt32 frames{}; // the most in a packet
    std::span<const Byte> packet;
    AudioStreamPacketDescription description{};
    ~State() { if (converter) AudioConverterDispose(converter); }

    static OSStatus supply(AudioConverterRef, UInt32* packets, AudioBufferList* data, AudioStreamPacketDescription** descriptions, void* self) {
        auto& s = *static_cast<State*>(self);
        if (s.packet.empty()) { *packets = 0; return no_more_input; }
        s.description = {0, 0, UInt32(s.packet.size())};
        data->mBuffers[0] = {s.out.mChannelsPerFrame, UInt32(s.packet.size()), const_cast<Byte*>(s.packet.data())};
        if (descriptions) *descriptions = &s.description;
        s.packet = {};
        *packets = 1;
        return noErr;
    }
};
SoundDecoder::SoundDecoder() = default;
SoundDecoder::~SoundDecoder() = default;

std::unique_ptr<SoundDecoder> SoundDecoder::open(SoundFormat format, Dword rate, Word channels, std::span<const Byte> config) {
    AudioStreamBasicDescription in{};
    in.mSampleRate = rate;
    in.mChannelsPerFrame = channels;
    std::vector<Byte> cookie(config.begin(), config.end());
    switch (format) {
    case SoundFormat::aac: {
        in.mFormatID = kAudioFormatMPEG4AAC;
        cookie = es_descriptor(config);
        // The layers of a stream, the most complete one first.
        const AudioFormatInfo info{in, cookie.data(), UInt32(cookie.size())};
        std::array<AudioFormatListItem, 8> list;
        UInt32 size = sizeof list;
        if (AudioFormatGetProperty(kAudioFormatProperty_FormatList, sizeof info, &info, &size, list.data()) || size < sizeof list[0]) return {};
        in = list[0].mASBD;
        break;
    }
    case SoundFormat::mpeg1: in.mFormatID = kAudioFormatMPEGLayer1; in.mFramesPerPacket = 384; break;
    case SoundFormat::mpeg2: in.mFormatID = kAudioFormatMPEGLayer2; in.mFramesPerPacket = 1152; break;
    case SoundFormat::mpeg3: in.mFormatID = kAudioFormatMPEGLayer3; in.mFramesPerPacket = rate >= 32000 ? 1152 : 576; break;
    case SoundFormat::alac: {
        in.mFormatID = kAudioFormatAppleLossless;

        const auto* p = cookie.data();
        // ALACSpecificConfig: frame length, bit depth.
        if (cookie.size() < 24) return {};
        in.mFramesPerPacket = UInt32(p[0]) << 24 | UInt32(p[1]) << 16 | UInt32(p[2]) << 8 | p[3];
        in.mFormatFlags = p[5] == 16 ? kAppleLosslessFormatFlag_16BitSourceData : p[5] == 20 ? kAppleLosslessFormatFlag_20BitSourceData
                        : p[5] == 24 ? kAppleLosslessFormatFlag_24BitSourceData : kAppleLosslessFormatFlag_32BitSourceData;
        break;
    }
    }
    if (!in.mFramesPerPacket || in.mFramesPerPacket > 1 << 20 || !in.mChannelsPerFrame || in.mSampleRate < 1) return {};
    std::unique_ptr<SoundDecoder> d(new SoundDecoder);
    d->s_ = std::make_unique<State>();
    auto& s = *d->s_;
    s.out = float_format(Dword(in.mSampleRate), Word(in.mChannelsPerFrame));
    s.frames = in.mFramesPerPacket;
    if (AudioConverterNew(&in, &s.out, &s.converter)) return {};
    if (format == SoundFormat::aac || format == SoundFormat::alac)
        if (AudioConverterSetProperty(s.converter, kAudioConverterDecompressionMagicCookie, UInt32(cookie.size()), cookie.data())) return {};
    AudioConverterPrimeInfo prime{};
    AudioConverterSetProperty(s.converter, kAudioConverterPrimeInfo, sizeof prime, &prime);
    return d;
}

Dword SoundDecoder::rate() const { return Dword(s_->out.mSampleRate); }
Word SoundDecoder::channels() const { return Word(s_->out.mChannelsPerFrame); }

bool SoundDecoder::decode(std::span<const Byte> packet, std::vector<float>& out) {
    if (packet.empty() || packet.size() > 1 << 24) return false;
    s_->packet = packet;
    const auto channels = s_->out.mChannelsPerFrame;
    for (;;) {
        const auto start = out.size();
        out.resize(start + std::size_t(s_->frames) * channels);
        UInt32 frames = s_->frames;
        AudioBufferList list{1, {{channels, UInt32(frames * channels * 4), out.data() + start}}};
        const auto status = AudioConverterFillComplexBuffer(s_->converter, State::supply, s_.get(), &frames, &list, nullptr);
        out.resize(start + std::size_t(frames) * channels);
        if (status && status != no_more_input) {
            AudioConverterReset(s_->converter);
            s_->packet = {};
            return false;
        }
        if (status || !frames) return true;
    }
}
void SoundDecoder::reset() { AudioConverterReset(s_->converter); }

struct SoundEncoder::State {
    AudioConverterRef converter{};
    UInt32 channels{}, most{};
    std::vector<float> waiting, given; // `given` must outlive the call that read it
    bool ended{};
    ~State() { if (converter) AudioConverterDispose(converter); }

    static OSStatus supply(AudioConverterRef, UInt32* packets, AudioBufferList* data, AudioStreamPacketDescription**, void* self) {
        auto& s = *static_cast<State*>(self);
        const auto frames = std::min<std::size_t>(*packets, s.waiting.size() / s.channels);
        if (!frames) {
            *packets = 0;
            return s.ended ? noErr : no_more_input;
        }
        s.given.assign(s.waiting.begin(), s.waiting.begin() + std::ptrdiff_t(frames * s.channels));
        s.waiting.erase(s.waiting.begin(), s.waiting.begin() + std::ptrdiff_t(frames * s.channels));
        data->mBuffers[0] = {s.channels, UInt32(s.given.size() * 4), s.given.data()};
        *packets = UInt32(frames);
        return noErr;
    }
    bool drain(std::vector<std::vector<Byte>>& out) {
        for (;;) {
            std::vector<Byte> packet(most);
            AudioBufferList list{1, {{channels, most, packet.data()}}};
            AudioStreamPacketDescription description{};
            UInt32 packets = 1;
            const auto status = AudioConverterFillComplexBuffer(converter, supply, this, &packets, &list, &description);
            if (status && status != no_more_input) return false;
            if (!packets) return true;
            packet.resize(description.mDataByteSize);
            out.push_back(std::move(packet));
            if (status) return true;
        }
    }
};
SoundEncoder::SoundEncoder() = default;
SoundEncoder::~SoundEncoder() = default;

std::unique_ptr<SoundEncoder> SoundEncoder::open(Dword rate, Word channels, Dword bitrate) {
    const auto in = float_format(rate, channels);
    AudioStreamBasicDescription coded{};
    coded.mSampleRate = rate;
    coded.mFormatID = kAudioFormatMPEG4AAC;
    coded.mChannelsPerFrame = channels;
    coded.mFramesPerPacket = UInt32(frames);
    std::unique_ptr<SoundEncoder> e(new SoundEncoder);
    e->s_ = std::make_unique<State>();
    auto& s = *e->s_;
    s.channels = channels;
    if (AudioConverterNew(&in, &coded, &s.converter)) return {};
    const UInt32 bits = bitrate;
    if (bits) AudioConverterSetProperty(s.converter, kAudioConverterEncodeBitRate, sizeof bits, &bits); // else its default
    UInt32 size = sizeof s.most;
    if (AudioConverterGetProperty(s.converter, kAudioConverterPropertyMaximumOutputPacketSize, &size, &s.most)) return {};
    return e;
}
bool SoundEncoder::encode(std::span<const float> in, std::vector<std::vector<Byte>>& out) {
    s_->waiting.insert(s_->waiting.end(), in.begin(), in.end());
    // The converter keeps a partial packet, so only whole ones are offered.
    if (s_->waiting.size() < frames * s_->channels) return true;
    return s_->drain(out);
}
void SoundEncoder::finish(std::vector<std::vector<Byte>>& out) {
    s_->ended = true;
    s_->drain(out);
    s_->ended = false;
    s_->waiting.clear();
    AudioConverterReset(s_->converter);
}

// ---- Pictures ----------------------------------------------------------

namespace {
VideoFrame copy_frame(CVImageBufferRef image, std::int64_t tag) {
    VideoFrame f;
    f.tag = tag;
    f.width = Dword(CVPixelBufferGetWidth(image));
    f.height = Dword(CVPixelBufferGetHeight(image));
    if (CVPixelBufferGetPlaneCount(image) != 2 || CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return {};
    const auto half = (f.height + 1) / 2;
    const auto wide = (f.width + 1) & ~1u;
    f.nv12.resize(std::size_t(wide) * (f.height + half));
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto* from = static_cast<const Byte*>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
        const auto pitch = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        auto* to = f.nv12.data() + (plane ? std::size_t(wide) * f.height : 0);
        const auto rows = plane ? half : f.height;
        for (Dword y = 0; y < rows; ++y) std::copy_n(from + y * pitch, std::min<std::size_t>(plane ? wide : f.width, pitch), to + std::size_t(y) * wide);
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    f.width = wide;
    return f;
}
Owned<CFDictionaryRef> dictionary(std::initializer_list<std::pair<CFStringRef, CFTypeRef>> items) {
    std::vector<const void*> keys, values;
    for (const auto& [k, v] : items) { keys.push_back(k); values.push_back(v); }
    return Owned(CFDictionaryCreate(nullptr, keys.data(), values.data(), CFIndex(keys.size()), &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
}
Owned<CFNumberRef> number(std::int32_t v) { return Owned(CFNumberCreate(nullptr, kCFNumberSInt32Type, &v)); }

Owned<CMSampleBufferRef> sample(std::span<const Byte> data, CMFormatDescriptionRef format, std::int64_t tag) {
    Owned<CMBlockBufferRef> block;
    if (CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, data.size(), nullptr, nullptr, 0, data.size(), kCMBlockBufferAssureMemoryNowFlag, block.out()) ||
        CMBlockBufferReplaceDataBytes(data.data(), block.get(), 0, data.size())) return {};
    const CMSampleTimingInfo timing{kCMTimeInvalid, CMTimeMake(tag, 10'000'000), kCMTimeInvalid};
    const std::size_t size = data.size();
    Owned<CMSampleBufferRef> out;
    if (CMSampleBufferCreateReady(nullptr, block.get(), format, 1, 1, &timing, 1, &size, out.out())) return {};
    return out;
}
} // namespace

struct HostVideoDecoder::State {
    VTDecompressionSessionRef session{};
    Owned<CMVideoFormatDescriptionRef> format;
    std::optional<VideoFrame> result;
    ~State() {
        if (!session) return;
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    static void done(void* self, void* tag, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
        if (status || !image) return;
        auto f = copy_frame(image, *static_cast<std::int64_t*>(tag));
        if (!f.nv12.empty()) static_cast<State*>(self)->result = std::move(f);
    }
};
HostVideoDecoder::HostVideoDecoder() = default;
HostVideoDecoder::~HostVideoDecoder() = default;

static Owned<CMVideoFormatDescriptionRef> describe(Dword codec, Dword width, Dword height, const std::map<std::string, std::vector<Byte>>& atoms) {
    const Owned<CFMutableDictionaryRef> parts(CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    for (const auto& [name, bytes] : atoms) {
        const Owned<CFStringRef> key(CFStringCreateWithCString(nullptr, name.c_str(), kCFStringEncodingASCII));
        const Owned<CFDataRef> value(CFDataCreate(nullptr, bytes.data(), CFIndex(bytes.size())));
        CFDictionarySetValue(parts.get(), key.get(), value.get());
    }
    const auto extensions = dictionary({{kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, parts.get()}});
    Owned<CMVideoFormatDescriptionRef> format;
    CMVideoFormatDescriptionCreate(nullptr, codec, std::int32_t(width), std::int32_t(height), atoms.empty() ? nullptr : extensions.get(), format.out());
    return format;
}

std::unique_ptr<HostVideoDecoder> HostVideoDecoder::open(Dword codec, Dword width, Dword height, const std::map<std::string, std::vector<Byte>>& atoms) {
    std::unique_ptr<HostVideoDecoder> d(new HostVideoDecoder);
    d->s_ = std::make_unique<State>();
    auto& s = *d->s_;
    s.format = describe(codec, width, height, atoms);
    if (!s.format) return {};
    const auto pixels = number(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    const auto attributes = dictionary({{kCVPixelBufferPixelFormatTypeKey, pixels.get()}});
    const VTDecompressionOutputCallbackRecord callback{State::done, &s};
    if (VTDecompressionSessionCreate(nullptr, s.format.get(), nullptr, attributes.get(), &callback, &s.session)) return {};
    return d;
}
bool HostVideoDecoder::change(Dword codec, Dword width, Dword height, const std::map<std::string, std::vector<Byte>>& atoms) {
    auto format = describe(codec, width, height, atoms);
    if (!format || !VTDecompressionSessionCanAcceptFormatDescription(s_->session, format.get())) return false;
    s_->format = std::move(format);
    return true;
}

std::optional<VideoFrame> HostVideoDecoder::decode(std::span<const Byte> packet, std::int64_t tag) {
    const auto in = sample(packet, s_->format.get(), tag);
    if (!in) return {};
    s_->result.reset();
    // Without the asynchronous flag the callback runs before this returns.
    if (VTDecompressionSessionDecodeFrame(s_->session, in.get(), 0, &tag, nullptr)) return {};
    VTDecompressionSessionWaitForAsynchronousFrames(s_->session);
    return std::exchange(s_->result, std::nullopt);
}

struct HostVideoEncoder::State {
    VTCompressionSessionRef session{};
    Dword width{}, height{};
    std::vector<VideoPacket> packets;
    std::vector<Byte> header;
    ~State() {
        if (!session) return;
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
    }
    static void done(void* self, void*, OSStatus status, VTEncodeInfoFlags, CMSampleBufferRef buffer) {
        if (status || !buffer) return;
        auto& s = *static_cast<State*>(self);
        VideoPacket p;
        p.key = true;
        if (const auto list = CMSampleBufferGetSampleAttachmentsArray(buffer, false); list && CFArrayGetCount(list)) {
            const auto first = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, 0));
            const void* flag{};
            if (CFDictionaryGetValueIfPresent(first, kCMSampleAttachmentKey_NotSync, &flag)) p.key = !CFBooleanGetValue(static_cast<CFBooleanRef>(flag));
        }
        const auto ticks = [](CMTime t) { return t.flags & kCMTimeFlags_Valid ? CMTimeConvertScale(t, 10'000'000, kCMTimeRoundingMethod_RoundHalfAwayFromZero).value : 0; };
        p.time = ticks(CMSampleBufferGetPresentationTimeStamp(buffer));
        p.duration = ticks(CMSampleBufferGetDuration(buffer));
        const auto decode = CMSampleBufferGetDecodeTimeStamp(buffer);
        p.decode_time = decode.flags & kCMTimeFlags_Valid ? ticks(decode) : p.time;
        constexpr Byte start[]{0, 0, 0, 1};
        const auto format = CMSampleBufferGetFormatDescription(buffer);
        if (p.key) {
            s.header.clear();
            std::size_t count = 0;
            CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, nullptr, nullptr, &count, nullptr);
            for (std::size_t i = 0; i < count; ++i) {
                const std::uint8_t* set{};
                std::size_t size{};
                if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &set, &size, nullptr, nullptr)) return;
                s.header.insert(s.header.end(), start, start + 4);
                s.header.insert(s.header.end(), set, set + size);
            }
            p.data = s.header;
        }
        const auto block = CMSampleBufferGetDataBuffer(buffer);
        std::vector<Byte> data(CMBlockBufferGetDataLength(block));
        if (CMBlockBufferCopyDataBytes(block, 0, data.size(), data.data())) return;
        for (std::size_t at = 0; at + 4 <= data.size();) {
            const auto size = std::size_t(data[at]) << 24 | std::size_t(data[at + 1]) << 16 | std::size_t(data[at + 2]) << 8 | data[at + 3];
            if (size > data.size() - at - 4) return;
            p.data.insert(p.data.end(), start, start + 4);
            p.data.insert(p.data.end(), data.begin() + std::ptrdiff_t(at + 4), data.begin() + std::ptrdiff_t(at + 4 + size));
            at += 4 + size;
        }
        s.packets.push_back(std::move(p));
    }
};
HostVideoEncoder::HostVideoEncoder() = default;
HostVideoEncoder::~HostVideoEncoder() = default;

std::unique_ptr<HostVideoEncoder> HostVideoEncoder::open(const Settings& t) {
    std::unique_ptr<HostVideoEncoder> e(new HostVideoEncoder);
    e->s_ = std::make_unique<State>();
    auto& s = *e->s_;
    s.width = t.width;
    s.height = t.height;
    if (VTCompressionSessionCreate(nullptr, std::int32_t(t.width), std::int32_t(t.height), kCMVideoCodecType_H264, nullptr, nullptr, nullptr, State::done, &s, &s.session)) return {};
    const auto set = [&](CFStringRef key, CFTypeRef value) { VTSessionSetProperty(s.session, key, value); };
    set(kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
    // Without reordering a file has the decoding order in its times.
    set(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    set(kVTCompressionPropertyKey_ProfileLevel, t.profile <= 66 ? kVTProfileLevel_H264_Baseline_AutoLevel
                                              : t.profile >= 100 ? kVTProfileLevel_H264_High_AutoLevel : kVTProfileLevel_H264_Main_AutoLevel);
    if (t.bitrate) set(kVTCompressionPropertyKey_AverageBitRate, number(std::int32_t(std::min(t.bitrate, 1u << 30))).get());
    if (t.scale) set(kVTCompressionPropertyKey_ExpectedFrameRate, number(std::int32_t(std::max(1u, t.rate / t.scale))).get());
    if (t.keyframes) set(kVTCompressionPropertyKey_MaxKeyFrameInterval, number(std::int32_t(t.keyframes)).get());
    return e;
}
bool HostVideoEncoder::encode(std::span<const Byte> nv12, std::int64_t time, std::int64_t duration, std::vector<VideoPacket>& out) {
    auto& s = *s_;
    if (nv12.size() < std::size_t(s.width) * s.height * 3 / 2) return false;
    Owned<CVPixelBufferRef> image;
    if (CVPixelBufferCreate(nullptr, s.width, s.height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, nullptr, image.out()) ||
        CVPixelBufferLockBaseAddress(image.get(), 0)) return false;
    for (unsigned plane = 0; plane < 2; ++plane) {
        auto* to = static_cast<Byte*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), plane));
        const auto pitch = CVPixelBufferGetBytesPerRowOfPlane(image.get(), plane);
        const auto* from = nv12.data() + (plane ? std::size_t(s.width) * s.height : 0);
        for (Dword y = 0; y < (plane ? s.height / 2 : s.height); ++y) std::copy_n(from + std::size_t(y) * s.width, s.width, to + y * pitch);
    }
    CVPixelBufferUnlockBaseAddress(image.get(), 0);
    if (VTCompressionSessionEncodeFrame(s.session, image.get(), CMTimeMake(time, 10'000'000), CMTimeMake(duration, 10'000'000), nullptr, nullptr, nullptr)) return false;
    VTCompressionSessionCompleteFrames(s.session, CMTimeMake(time, 10'000'000));
    out.insert(out.end(), std::make_move_iterator(s.packets.begin()), std::make_move_iterator(s.packets.end()));
    s.packets.clear();
    return true;
}
void HostVideoEncoder::finish(std::vector<VideoPacket>& out) {
    VTCompressionSessionCompleteFrames(s_->session, kCMTimeInvalid);
    out.insert(out.end(), std::make_move_iterator(s_->packets.begin()), std::make_move_iterator(s_->packets.end()));
    s_->packets.clear();
}
std::vector<Byte> HostVideoEncoder::header() const { return s_->header; }

} // namespace transmute::win64::media
