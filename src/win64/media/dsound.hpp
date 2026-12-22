#pragma once

#include "win64/media/wave.hpp"

// DirectSound on the offline output. Buffers play in real time: a thread of
// the program mixes what every device has played since it last looked, hands
// the result to AudioOutput and sets the events of the positions passed.
namespace transmute::win64::media::dsound {

constexpr Dword ds_allocated = 0x8878000a, ds_no_control = 0x8878001e, ds_invalid_call = 0x88780032, ds_need_priority = 0x88780046,
                ds_bad_format = 0x88780064, ds_no_driver = 0x88780078, ds_initialized = 0x88780082, ds_uninitialized = 0x887800aa,
                ds_not_found = 0x88781161;

// The one device there is, and the endpoint waveOutMessage names too.
constexpr Guid playback_device = guid(0x6d6d7063, 0, 0x4000, {0x80, 0, 0, 0, 0, 0, 0, 1});
constexpr std::u16string_view device_name = u"Transmute Offline PCM", device_module = u"{0.0.0.00000000}.{6d6d7063-0000-4000-8000-000000000001}";

enum : Dword {
    caps_primary = 1, caps_static = 2, caps_hardware = 4, caps_software = 8, caps_3d = 0x10, caps_frequency = 0x20, caps_pan = 0x40,
    caps_volume = 0x80, caps_notify = 0x100, caps_effects = 0x200, caps_mute_far = 0x20000, caps_defer = 0x40000,
};

struct Vector { float x{}, y{}, z{}; };
struct Source3d { // DS3DBUFFER
    Dword size{64};
    Vector position, velocity;
    Dword inside{360}, outside{360};
    Vector cone{0, 0, 1};
    Long outside_volume{};
    float nearest{1}, farthest{1e9f};
    Dword mode{}; // DS3DMODE_NORMAL, _HEADRELATIVE, _DISABLE
};
struct Listener { // DS3DLISTENER
    Dword size{64};
    Vector position, velocity, front{0, 0, 1}, top{0, 1, 0};
    float distance{1}, rolloff{1}, doppler{1};
};
static_assert(sizeof(Source3d) == 64 && sizeof(Listener) == 64);

// How a sound reaches the two ears.
struct Heard {
    double left{1}, right{1}, speed{1};
    bool operator==(const Heard&) const = default;
};
Heard hear(const Source3d& source, const Listener& listener, bool mute_far);

struct Notice { Dword offset; Va event; }; // the offset is ~0 for the end of playing

// The samples of a buffer and of its duplicates.
struct Samples {
    VirtualMemory& vm;
    Memory& memory;
    Va address;
    Dword size;
    std::map<Dword, Dword> locked; // offset, length
    Samples(Context& x, Dword bytes);
    void silence(Byte value);
    ~Samples() { vm.release(address); }
    Samples(const Samples&) = delete;
};

struct Effect {
    Guid id;
    Ptr object, in_place; // IMediaObject and IMediaObjectInPlace
};

// What the mixer knows of a buffer.
struct Voice {
    Wave format;
    std::shared_ptr<Samples> samples;
    Dword frequency{};
    Long volume{}, pan{};
    bool playing{}, looping{}, silent{};
    std::optional<Source3d> source; // as last applied
    bool mute_far{};
    std::vector<Notice> notices;
    std::vector<Effect> effects;

    std::uint32_t start{};   // the frame playing began at
    std::uint64_t passed{};  // frames since, in 32.32 fixed point
    std::vector<Frame> ahead; // frames read, from number `first` on
    std::uint64_t first{};
    unsigned moves{};

    std::uint32_t length() const { return samples->size / format.align; }
    std::uint32_t frame() const { return std::uint32_t((start + (passed >> 32)) % length()); }
    Dword offset() const { return frame() * format.align; }
    void move(std::uint32_t frame) { start = frame, passed = 0, first = 0, ahead.clear(), ++moves; }
};

struct Device {
    Dword rate{44100};
    Long volume{}, pan{}; // the primary buffer's
    Listener listener;
    std::vector<std::shared_ptr<Voice>> playing;
    double origin{};
    std::uint64_t done{}; // frames mixed since then
    bool busy{};          // an effect is running
};

// Plays what is due up to now. May call effects and set events, so the
// program can change anything while it runs.
void advance(Context& x, const std::shared_ptr<Device>& device);
void play(Context& x, const std::shared_ptr<Device>& device, const std::shared_ptr<Voice>& voice);
void stop(Device& device, Voice& voice);
void signal_end(Context& x, const Voice& voice);
double loudness(Long hundredths); // the factor of a volume in hundredths of a decibel

constexpr Guid iid_media_object = guid(0xd8ad0f58, 0x5494, 0x4102, {0x97, 0xc5, 0xec, 0x79, 0x8e, 0x59, 0xbc, 0xf4});
constexpr Guid iid_in_place = guid(0x651b9ad0, 0x0fc7, 0x4aa9, {0x95, 0x38, 0xd8, 0x99, 0x31, 0x01, 0x07, 0x41});

} // namespace transmute::win64::media::dsound
