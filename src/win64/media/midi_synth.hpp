#pragma once

#include "win64/media/wave.hpp"

// General MIDI sound: a synthesizer of the platform behind a small
// interface, and standard MIDI files. Written from the MIDI 1.0
// specification and its file format and General MIDI supplements.
namespace transmute::win64::media {

class Synth {
public:
    static constexpr Dword rate = 44100;
    virtual ~Synth() = default;
    // One complete message, a system exclusive one with its F0 and F7.
    virtual void send(std::span<const Byte> message) = 0;
    virtual void render(std::span<Frame> out) = 0;
    static bool available();
    static std::unique_ptr<Synth> open();
};

// Splits bytes into messages. A message can come in several pieces, and its
// status byte can be left out when it is that of the message before.
class MidiParser {
    std::vector<Byte> message_;
    Byte running_{};
public:
    static unsigned length(Byte status); // of a whole message; zero for F0
    void reset() { message_.clear(); running_ = 0; }
    template<class F> void feed(std::span<const Byte> bytes, F&& take) {
        for (const auto b : bytes) {
            if (b >= 0xf8) { // real time, even inside another message
                take(std::span(&b, 1));
                continue;
            }
            if (b & 0x80) {
                const bool ends = b == 0xf7 && !message_.empty() && message_[0] == 0xf0;
                if (!ends) message_.clear();
                message_.push_back(b);
                running_ = b < 0xf0 ? b : 0;
                if (!ends && (b == 0xf0 || length(b) != 1)) continue;
            } else {
                if (message_.empty()) {
                    if (!running_) continue;
                    message_.push_back(running_);
                }
                if (message_.size() >= limit) continue;
                message_.push_back(b);
                if (message_[0] == 0xf0 || message_.size() < length(message_[0])) continue;
            }
            take(std::span<const Byte>(message_));
            message_.clear();
        }
    }
    static constexpr std::size_t limit = 1 << 20;
};

// A synthesizer that plays into the output. It costs nothing until the
// first message, or while it is silent.
class MidiVoice {
    std::unique_ptr<Synth> synth_;
    bool failed_{}, awake_{};
    double master_{1};     // set by system exclusive messages
    std::size_t quiet_{};  // frames of silence so far
public:
    void send(std::span<const Byte> message);
    // All notes off and all controllers back.
    void reset();
    // Plays the next frames; the sides are factors from 0 to 1.
    void advance(AudioOutput& out, std::size_t frames, double left, double right);
};

// What midiOutSetVolume set for the device: left in the low half.
Dword midi_volume(Context& x);

// A standard MIDI file with its tracks merged.
struct Score {
    struct Event { std::uint64_t tick; std::vector<Byte> message; };
    struct Tempo { std::uint64_t tick; double at, step; }; // from here on, seconds per tick
    std::vector<Event> events;
    std::vector<Tempo> tempos;  // at least one, the first at tick 0
    unsigned quarter{};         // ticks per quarter note, or zero:
    unsigned rate{};            // SMPTE frames per second (29 is 30 drop)
    std::uint64_t ticks{};      // the length

    double seconds(std::uint64_t tick) const;
    double tick(double seconds) const;
    static std::optional<Score> read(std::span<const Byte> file); // plain or in a RIFF
};

// Plays a score from any place in it.
class ScorePlayer {
    std::shared_ptr<const Score> score_;
    MidiVoice voice_;
    std::size_t next_{};
    std::int64_t at_{-1};
public:
    explicit ScorePlayer(std::shared_ptr<const Score> score) : score_(std::move(score)) {}
    const Score& score() const { return *score_; }
    // From one frame to another, both counted from the start.
    void play(AudioOutput& out, std::int64_t from, std::int64_t to, double left, double right);
};

} // namespace transmute::win64::media
