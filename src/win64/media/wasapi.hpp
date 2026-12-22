#pragma once

#include "win64/media/sound.hpp"
#include "win64/media/wave.hpp"

#include <deque>

// The Windows audio session API on the offline output: mmdevice.cpp has the
// devices and their properties, audio_session.cpp the sessions and volumes,
// audio_client.cpp the streams and the thread that plays them.
namespace transmute::win64::media::wasapi {

constexpr Dword audclnt(Word code) { return 0x88890000 | code; }
constexpr Dword au_not_initialized = audclnt(1), au_already_initialized = audclnt(2), au_wrong_endpoint = audclnt(3), au_not_stopped = audclnt(5),
                au_too_large = audclnt(6), au_out_of_order = audclnt(7), au_unsupported_format = audclnt(8), au_invalid_size = audclnt(9),
                au_operation_pending = audclnt(0xb), au_invalidated = audclnt(4), au_in_use = audclnt(0xa), au_periods_differ = audclnt(0x13), au_buffer_size = audclnt(0x16), au_event_not_expected = audclnt(0x11),
                au_event_not_set = audclnt(0x14), au_invalid_period = audclnt(0x20), au_invalid_flag = audclnt(0x21), au_not_offload = audclnt(0x22),
                au_offload_only = audclnt(0x23), au_buffer_empty = 0x08890001;
constexpr Dword e_not_found = 0x80070490, null_reference = 0x800706f4; // RPC_X_NULL_REF_POINTER

constexpr Dword mix_rate = 44100, mix_channels = 2, period_frames = mix_rate / 100;
constexpr unsigned passes_per_second = 100;
constexpr std::u16string_view endpoint_id = u"{0.0.0.00000000}.{6d6d7063-0000-4000-8000-000000000001}",
                              endpoint_name = u"Transmute Offline PCM";

// WAVEFORMATEXTENSIBLE of two channels at the mixing rate.
std::vector<Byte> stereo_format(bool real);

struct Session;

struct Packet { // of a stream that records what is played
    std::vector<Byte> data;
    std::uint32_t frames{};
    std::uint64_t position{};
    bool gap{};
    double time{};
};

struct Stream {
    Wave format;
    SoundLayout layout;
    double rate{};             // frames a second taken from the program
    Dword flags{};
    std::uint32_t capacity{};  // frames
    std::shared_ptr<Session> session;
    std::vector<float> levels; // by channel
    Va event{};
    bool running{}, begun{};   // `begun`: it ran once, so its event is set every period

    std::vector<Byte> queue;   // written, but not taken
    std::uint64_t taken{};     // frames
    double part{}, time{};     // of a frame, and when the last frames were taken
    std::uint32_t recent{};    // those frames, which are heard from then on
    std::unique_ptr<Resampler> resampler;
    std::vector<float> ready;  // at the output's rate
    bool draining{};

    // The device belongs to this stream alone. Its volumes do not count.
    bool exclusive{};
    std::uint32_t period{};    // frames, of an exclusive stream
    bool asked{};              // told to fill a buffer, which it has not done yet
    unsigned waited{};         // passes since then
    bool lost{};               // an exclusive stream took the device away

    std::deque<Packet> packets;
    std::uint64_t captured{};
    bool gap{true};

    // For renderers here: runs after every period while it is running.
    std::function<void(Context&, Stream&, std::uint32_t frames)> played;

    bool loopback() const { return flags & 0x20000; }
    // Two buffers take turns, and the event asks for the next one.
    bool alternates() const { return exclusive && flags & 0x40000; }
    std::uint32_t queued() const {
        if (!loopback()) return std::uint32_t(queue.size() / format.align);
        std::uint32_t n{};
        for (const auto& p : packets) n += p.frames;
        return n;
    }
};

struct Engine : State {
    std::vector<std::shared_ptr<Stream>> streams;
    std::vector<float> peaks = std::vector<float>(mix_channels);
    std::deque<std::function<void(Context&)>> tasks; // run on the engine's thread, for callbacks
    bool running{};

    void wake(Context& x); // starts the thread if there is none
    void later(Context& x, std::function<void(Context&)> task) { tasks.push_back(std::move(task)), wake(x); }
private:
    void loop(Context& x);
    void pass(Context& x);
};

struct Session {
    Guid id{}, grouping{};
    unsigned number{};
    std::u16string name, icon;
    float volume{1};
    bool mute{};
    std::vector<float> levels = std::vector<float>(mix_channels, 1.0f), peaks = std::vector<float>(mix_channels);
    std::vector<std::weak_ptr<Stream>> streams;
    std::vector<std::shared_ptr<Ptr>> events; // IAudioSessionEvents
    Dword last{};                             // the state last told

    Dword state() const; // AudioSessionState
};
std::shared_ptr<Session> find_session(Context& x, const Guid& id);
// Tells the listeners when the state changed.
void state_changed(Context& x, const std::shared_ptr<Session>& session);
// Tells them that an exclusive stream took the device.
void overridden(Context& x, const std::shared_ptr<Session>& session);

// The controls of a session. `owner` is the client they came from and is
// referenced by them, as the service objects of a client keep it alive.
std::shared_ptr<Object> make_session_control(Context& x, std::shared_ptr<Session> session, std::shared_ptr<Object> owner);
std::shared_ptr<Object> make_session_manager(Context& x);
std::shared_ptr<Object> make_endpoint_volume(Context& x);
std::shared_ptr<Object> make_meter(Context& x);
std::shared_ptr<Object> make_audio_client(Context& x);

constexpr Guid iid_audio_client = guid(0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}),
               iid_audio_client2 = guid(0x726778cd, 0xf60a, 0x4eda, {0x82, 0xde, 0xe4, 0x76, 0x10, 0xcd, 0x78, 0xaa}),
               iid_audio_client3 = guid(0x7ed4ee07, 0x8e67, 0x4cd4, {0x8c, 0x1a, 0x2b, 0x7a, 0x59, 0x87, 0xad, 0x42}),
               iid_session_control = guid(0xf4b1a599, 0x7266, 0x4319, {0xa8, 0xca, 0xe7, 0x0a, 0xcb, 0x11, 0xe8, 0xcd}),
               iid_simple_volume = guid(0x87ce5498, 0x68d6, 0x44e5, {0x92, 0x15, 0x6d, 0xa4, 0x7e, 0xf8, 0x83, 0xd8}),
               iid_channel_volume = guid(0x1c158861, 0xb533, 0x4b30, {0xb1, 0xcf, 0xe8, 0x53, 0xe5, 0x1c, 0x59, 0xb8}),
               iid_session_manager = guid(0xbfa971f1, 0x4d5e, 0x40bb, {0x93, 0x5e, 0x96, 0x70, 0x39, 0xbf, 0xbe, 0xe4}),
               iid_session_manager2 = guid(0x77aa99a0, 0x1bd6, 0x484f, {0x8b, 0xc7, 0x2c, 0x65, 0x4c, 0x9a, 0x9b, 0x6f}),
               iid_endpoint_volume = guid(0x5cdf2c82, 0x841e, 0x4546, {0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a}),
               iid_endpoint_volume_ex = guid(0x66e11784, 0xf695, 0x4f28, {0xa5, 0x05, 0xa7, 0x08, 0x00, 0x81, 0xa7, 0x8f}),
               iid_meter = guid(0xc02216f6, 0x8c67, 0x4b5b, {0x9d, 0x00, 0xd0, 0x08, 0xe7, 0x3e, 0x00, 0x64});

} // namespace transmute::win64::media::wasapi
