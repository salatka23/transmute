#include "win64/media/midi_synth.hpp"

#include <cstdio>

// The synthesizer's pitch and loudness, message splitting and MIDI files.
// Everything is computed; no sound device is opened.
using namespace transmute::win64::media;

namespace {

int line;
#define CHECK(x) do { if (!(x)) { line = __LINE__; return false; } } while (0)

struct Heard { double rate; int peak; };
Heard listen(Synth& s, unsigned frames) {
    std::vector<Frame> pcm(frames);
    s.render(pcm);
    unsigned crossings = 0;
    int peak = 0;
    for (unsigned i = 1; i < frames; ++i) {
        crossings += pcm[i - 1].left < 0 && pcm[i].left >= 0;
        peak = std::max(peak, std::abs(int(pcm[i].left)));
    }
    return {crossings * double(Synth::rate) / frames, peak};
}

bool pitch() {
    CHECK(Synth::available());
    const auto s = Synth::open();
    CHECK(s && listen(*s, 1000).peak == 0);
    s->send(std::array<Byte, 2>{0xc3, 79}); // ocarina, close to a sine
    for (const auto& [note, hertz] : {std::pair<Byte, double>{69, 440}, {81, 880}, {60, 261.63}}) {
        s->send(std::array<Byte, 3>{0x93, note, 100});
        listen(*s, 8820);
        const auto heard = listen(*s, 22050);
        CHECK(heard.peak > 500 && std::abs(heard.rate - hertz) < hertz * .03);
        s->send(std::array<Byte, 3>{0x83, note, 0});
        listen(*s, 88200);
    }
    return true;
}

bool messages() {
    std::vector<std::vector<Byte>> seen;
    MidiParser p;
    const auto feed = [&](std::vector<Byte> bytes) {
        seen.clear();
        p.feed(bytes, [&](std::span<const Byte> m) { seen.emplace_back(m.begin(), m.end()); });
    };
    feed({0x90, 60, 100, 62, 100, 0xc1, 5, 6});
    CHECK((seen == std::vector<std::vector<Byte>>{{0x90, 60, 100}, {0x90, 62, 100}, {0xc1, 5}, {0xc1, 6}}));
    feed({0xf0, 1, 2});
    CHECK(seen.empty());
    feed({3, 0xf8, 4, 0xf7, 9, 9});
    CHECK((seen == std::vector<std::vector<Byte>>{{0xf8}, {0xf0, 1, 2, 3, 4, 0xf7}}));
    feed({0x80, 60, 0xb0, 7, 1, 0xf6});
    CHECK((seen == std::vector<std::vector<Byte>>{{0xb0, 7, 1}, {0xf6}}));
    return true;
}

void big(std::vector<Byte>& out, std::uint32_t v, int bytes) { while (bytes--) out.push_back(Byte(v >> 8 * bytes)); }
std::vector<Byte> file(int kind, std::uint32_t division, std::vector<std::vector<Byte>> tracks) {
    std::vector<Byte> out{'M', 'T', 'h', 'd'};
    big(out, 6, 4), big(out, kind, 2), big(out, std::uint32_t(tracks.size()), 2), big(out, division, 2);
    for (const auto& t : tracks) {
        out.insert(out.end(), {'M', 'T', 'r', 'k'});
        big(out, std::uint32_t(t.size()), 4);
        out.insert(out.end(), t.begin(), t.end());
    }
    return out;
}

bool files() {
    // 96 ticks at 120 a minute, then 96 at 60 a minute.
    const std::vector<Byte> tempo{0, 0xff, 0x51, 3, 7, 0xa1, 0x20, 96, 0xff, 0x51, 3, 0x0f, 0x42, 0x40, 0, 0xff, 0x2f, 0};
    const std::vector<Byte> notes{0, 0x90, 60, 100, 96, 60, 0, 96, 0xf0, 3, 1, 2, 0xf7, 0, 0xff, 0x2f, 0};
    const auto plain = file(1, 96, {tempo, notes});
    auto s = Score::read(plain);
    CHECK(s && s->quarter == 96 && s->ticks == 192 && s->events.size() == 3 && s->tempos.size() == 2);
    CHECK((s->events[1].message == std::vector<Byte>{0x90, 60, 0}) && (s->events[2].message == std::vector<Byte>{0xf0, 1, 2, 0xf7}));
    CHECK(std::abs(s->seconds(96) - .5) < 1e-9 && std::abs(s->seconds(192) - 1.5) < 1e-9 && std::abs(s->tick(1) - 144) < 1e-6);
    // The same in a RIFF, the patterns of type 2 one after the other, and SMPTE time.
    std::vector<Byte> riff{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'R', 'M', 'I', 'D', 'd', 'a', 't', 'a', Byte(plain.size()), 0, 0, 0};
    riff.insert(riff.end(), plain.begin(), plain.end());
    CHECK((s = Score::read(riff)) && s->events.size() == 3);
    CHECK((s = Score::read(file(2, 96, {notes, notes}))) && s->ticks == 384 && s->events[3].tick == 192);
    CHECK((s = Score::read(file(0, 0xe728, {notes}))) && s->rate == 25 && std::abs(s->seconds(1000) - 1) < 1e-9);
    // Damaged files are refused or cut short, and never read past their end.
    for (std::size_t n = 0; n < plain.size(); ++n) Score::read(std::span(plain).first(n));
    CHECK(!Score::read(file(3, 96, {notes})) && !Score::read(file(0, 0, {notes})) && !Score::read({}));
    CHECK((s = Score::read(file(0, 96, {{0, 60, 60}}))) && s->events.empty());

    // From the middle, notes that began before stay silent.
    AudioOutput all, end;
    const auto score = std::make_shared<const Score>(*Score::read(plain));
    ScorePlayer a(score), b(score);
    a.play(all, 0, 66150, 1, 1);
    b.play(end, 40000, 66150, 1, 1);
    CHECK(all.frames > 22050 && all.frames <= 66150 && end.frames == 0);
    return true;
}

} // namespace

int main() {
    if (pitch() && messages() && files()) return 0;
    std::fprintf(stderr, "midi_tests.cpp:%d failed\n", line);
    return 1;
}
