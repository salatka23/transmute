#pragma once

#include "win64/media/audio_codec.hpp"
#include "win64/media/core.hpp"

// The offline audio output that every playback API ends in. Samples are
// converted to 16 bit stereo and counted, never played: no host device is
// opened. Buffers last as long as they would on a real device unless the
// runtime was started with --audio instant.
namespace transmute::win64::media {

struct Frame { std::int16_t left, right; };
static_assert(sizeof(Frame) == 4);

struct AudioOutput : State {
    std::uint64_t frames{}, checksum{}; // FNV-1a of the frames' bytes, zero until the first
    void play(std::span<const Frame> pcm);
};

// Converts to what the output counts. Knows PCM and float formats only.
bool renderable(const Wave& format);
std::vector<Frame> render(const Wave& format, std::span<const Byte> data);

double now_seconds();

// Time in a stream that runs with the wall clock while it is not paused.
class PlayClock {
    double base_{}, started_{};
    bool running_{};
public:
    void run() { if (!running_) { started_ = now_seconds(); running_ = true; } }
    void pause() { base_ = seconds(); running_ = false; }
    void set(double at) { base_ = at; started_ = now_seconds(); }
    bool running() const { return running_; }
    double seconds() const { return base_ + (running_ ? now_seconds() - started_ : 0); }
};

// DriverCallback: `kind` is CALLBACK_WINDOW, _THREAD, _FUNCTION or _EVENT.
constexpr Dword callback_window = 0x10000, callback_thread = 0x20000, callback_function = 0x30000, callback_event = 0x50000,
                callback_mask = 0x70000;
void notify(Context& x, Dword kind, Va target, Va handle, Dword message, Va instance, Va first, Va second);

// A whole sound in the output's format, for PlaySound and MCI.
struct Sound {
    std::vector<Frame> pcm;
    Dword rate{};
};
// Decodes with whatever the ACM offers. Empty for unknown formats.
std::optional<Sound> decode_sound(const Wave& format, std::span<const Byte> data);

constexpr Dword mm_no_error = 0, mm_error = 1, mm_bad_device = 2, mm_not_enabled = 3, mm_allocated = 4, mm_bad_handle = 5,
                mm_no_driver = 6, mm_no_memory = 7, mm_not_supported = 8, mm_bad_error = 9, mm_bad_flag = 10, mm_bad_param = 11;

} // namespace transmute::win64::media
