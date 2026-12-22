#include "win64/media/wave.hpp"
#include "win64/media/sound.hpp"
#include "win64/media/xapo.hpp"

#include <algorithm>
#include <cmath>
#include <deque>

// XAudio2 2.7, 2.8 and 2.9 on the offline output. A thread of the program
// runs the graph of voices every ten milliseconds, as the real engine does,
// and calls the program's callbacks on the way.
namespace transmute::win64::media {
namespace {

constexpr Dword xa_invalid_call = 0x88960001;
constexpr Dword at_once = 0; // XAUDIO2_COMMIT_NOW and XAUDIO2_COMMIT_ALL
constexpr unsigned passes_per_second = 100;
constexpr std::uint64_t one = std::uint64_t{1} << 32;

struct Filter { // XAUDIO2_FILTER_PARAMETERS
    Dword type{};
    float frequency{1}, one_over_q{1};
    bool changes() const { return type || frequency != 1 || one_over_q != 1; }
};
struct FilterState { float low{}, band{}; };

void run_filter(const Filter& f, std::vector<FilterState>& states, std::vector<float>& sound, Dword channels) {
    if (!f.changes()) return;
    states.resize(channels);
    for (std::size_t i = 0; i + channels <= sound.size(); i += channels)
        for (Dword c = 0; c < channels; ++c) {
            auto& s = states[c];
            const auto in = sound[i + c];
            if (f.type >= 4) { // one pole
                s.low += f.frequency * (in - s.low);
                sound[i + c] = f.type == 4 ? s.low : in - s.low;
                continue;
            }
            s.low += f.frequency * s.band;
            const auto high = in - s.low - f.one_over_q * s.band;
            s.band += f.frequency * high;
            const float out[] = {s.low, s.band, high, s.low + high};
            sound[i + c] = out[f.type];
        }
}

// Where the speakers of a number of channels stand, in degrees to the right.
std::span<const int> speakers(Dword channels) {
    constexpr int low = 1000; // the low frequency channel is nowhere
    static constexpr int of[9][8] = {
        {}, {0}, {-30, 30}, {-30, 30, low}, {-30, 30, -150, 150}, {-30, 30, 0, -90, 90}, {-30, 30, 0, low, -90, 90},
        {-30, 30, 0, low, -90, 90, 180}, {-30, 30, 0, low, -150, 150, -90, 90},
    };
    return std::span(of[channels], channels);
}
// The documented default: every channel goes to the speakers next to its
// place, and mono sound to both front speakers.
std::vector<float> default_matrix(Dword from, Dword to) {
    std::vector<float> m(std::size_t{from} * to);
    const auto at = [&](Dword o, Dword i) -> float& { return m[std::size_t{o} * from + i]; };
    if (from == to || from > 8 || to > 8) {
        for (Dword i = 0; i < std::min(from, to); ++i) at(i, i) = 1;
        return m;
    }
    if (from == 1) {
        for (Dword o = 0; o < std::min(to, 2u); ++o) at(o, 0) = 1;
        return m;
    }
    const auto have = speakers(from), want = speakers(to);
    for (Dword i = 0; i < from; ++i) {
        if (const auto same = std::ranges::find(want, have[i]); same != want.end()) {
            at(Dword(same - want.begin()), i) = 1;
            continue;
        }
        if (have[i] == 1000) continue;
        // The nearest speaker on each side.
        int near[2] = {360, 360}, which[2] = {-1, -1};
        for (Dword o = 0; o < to; ++o) {
            if (want[o] == 1000) continue;
            const auto right = (want[o] - have[i] + 720) % 360, left = 360 - right;
            if (right < near[0]) near[0] = right, which[0] = int(o);
            if (left < near[1]) near[1] = left, which[1] = int(o);
        }
        if (which[0] < 0) continue;
        if (which[0] == which[1] || near[0] + near[1] >= 180) at(Dword(which[near[0] <= near[1] ? 0 : 1]), i) = 1;
        else for (int k : {0, 1}) at(Dword(which[k]), i) = float(near[1 - k]) / float(near[0] + near[1]);
    }
    return m;
}

struct Voice;

struct Send {
    std::weak_ptr<Voice> to;
    bool filtered{};
    Filter filter;
    std::vector<FilterState> states;
    std::vector<float> matrix;
    std::vector<float> last; // the frame before, for another rate
};
struct Effect {
    Ptr object, parameters; // IXAPO, IXAPOParameters
    bool enabled{}, in_place{};
    Dword in{}, out{};      // channels
};
struct Buffer {
    Dword flags{};
    Va data{}, context{};
    std::uint32_t frames{}, begin{}, end{}, loop_begin{}, loop_end{};
    Dword loops{};
    bool started{};
    std::uint32_t at{};
    std::vector<Byte> decoded;
};

struct Engine;

enum class Kind { source, submix, master };

struct Voice : Object {
    std::shared_ptr<Engine> engine;
    Kind kind{};
    Dword flags{}, channels{}, rate{}, stage{};
    Va callback{};
    std::vector<Send> sends;
    std::vector<Effect> effects;
    Filter filter;
    std::vector<FilterState> states;
    float volume{1};
    std::vector<float> levels; // by output channel
    std::vector<float> mix;    // what others sent, for the pass that runs
    bool heard{};              // someone sent something in this pass
    bool done{};               // it had its turn in this pass

    // Sources only.
    Wave format, pcm; // of the buffers, and decoded
    bool running{}, tails{};
    float ratio{1}, highest{2};
    std::deque<Buffer> queue;
    std::vector<Va> flushed; // contexts of buffers that will not play
    std::uint64_t played{};
    std::uint64_t part{};    // of a frame, that has been played already

    std::vector<const Interface*> interfaces() const override;
    std::weak_ptr<Voice> self() { return std::static_pointer_cast<Voice>(shared_from_this()); }
    void closing(Context& x) override { drop_effects(x); }

    Dword output_channels() const { return effects.empty() ? channels : effects.back().out; }
    Dword output_rate() const;
    bool old() const;

    // ---- Playing -------------------------------------------------------

    void tell(Context& x, unsigned slot) { if (callback) x.invoke(callback, slot); }
    void tell(Context& x, unsigned slot, Va value) { if (callback) x.invoke(callback, slot, value); }
    std::vector<float> read(Context& x, Buffer& b, std::uint32_t at, std::uint32_t count) {
        std::vector<Byte> raw(std::size_t{count} * pcm.align);
        const auto from = std::size_t{at} * pcm.align;
        if (format.kind() == tag_adpcm) {
            if (b.decoded.empty()) {
                const auto coded = read_array<Byte>(x.memory, b.data, blocks_of(b.frames) * format.align);
                if (const auto codec = open_audio(format, pcm)) codec->convert(coded, std::size_t{b.frames} * pcm.align, b.decoded);
                b.decoded.resize(std::size_t{b.frames} * pcm.align);
            }
            std::copy_n(b.decoded.begin() + std::ptrdiff_t(from), raw.size(), raw.begin());
        } else {
            x.memory.read(b.data + from, raw.data(), raw.size());
        }
        return to_float(pcm, raw);
    }
    Dword block_frames() const { return format.kind() == tag_adpcm ? Dword(format.extra[0] | format.extra[1] << 8) : 1; }
    std::size_t blocks_of(std::uint32_t frames) const { return (frames + block_frames() - 1) / block_frames(); }

    // Takes `whole` frames out of the queue, with the callbacks on the way.
    std::vector<float> take(Context& x, std::uint32_t whole) {
        std::vector<float> out;
        for (std::uint32_t got = 0; got < whole && !queue.empty();) {
            if (!queue.front().started) {
                queue.front().started = true;
                tell(x, 3, queue.front().context); // OnBufferStart
                if (queue.empty()) break;
            }
            auto& b = queue.front();
            const auto stop = b.loops ? b.loop_end : b.end;
            const auto run = std::min(whole - got, stop - std::min(stop, b.at));
            if (run) {
                const auto more = read(x, b, b.at, run);
                out.insert(out.end(), more.begin(), more.end());
            }
            b.at += run;
            got += run;
            played += run;
            if (b.at < stop) break;
            const auto context = b.context;
            if (b.loops) {
                if (b.loops != 255) --b.loops;
                b.at = b.loop_begin;
                tell(x, 5, context); // OnLoopEnd
                continue;
            }
            const bool last = b.flags & 0x40; // XAUDIO2_END_OF_STREAM
            queue.pop_front();
            if (last) played = 0;
            tell(x, 4, context); // OnBufferEnd
            if (last) tell(x, 2); // OnStreamEnd
        }
        return out;
    }
    // Plays `frames` frames at the output's rate, or less at the end.
    std::vector<float> play(Context& x, std::uint32_t frames, std::uint32_t& made) {
        const auto step = std::max<std::uint64_t>(1, std::uint64_t(std::llround(double(ratio) * rate / output_rate() * double(one))));
        const auto end = part + frames * step;
        const auto whole = std::uint32_t(end >> 32);
        auto in = take(x, whole);
        const auto got = in.size() / channels;
        // One frame more to interpolate with.
        if (got == whole && !queue.empty()) {
            auto& b = queue.front();
            const auto stop = b.loops ? b.loop_end : b.end;
            const auto more = read(x, b, b.at < stop ? b.at : b.loop_begin, 1);
            in.insert(in.end(), more.begin(), more.end());
        }
        const auto have = in.size() / channels;
        std::vector<float> out(std::size_t{frames} * channels);
        for (made = 0; made < frames; ++made) {
            const auto at = part + made * step, k = at >> 32;
            if (k >= have) break;
            const auto next = k + 1 < have ? k + 1 : k;
            const auto weight = float(double(at & (one - 1)) / double(one));
            for (Dword c = 0; c < channels; ++c) {
                const auto a = in[k * channels + c];
                out[std::size_t{made} * channels + c] = a + weight * (in[next * channels + c] - a);
            }
        }
        part = got < whole ? 0 : end & (one - 1);
        return out;
    }
    Dword bytes_wanted(std::uint32_t frames) const {
        std::uint64_t left{};
        for (const auto& b : queue) {
            if (b.loops) return 0;
            left += b.end - b.at;
        }
        const auto need = std::uint64_t(std::ceil(double(frames) * ratio * rate / output_rate()));
        return need > left ? Dword(blocks_of(std::uint32_t(need - left)) * format.align) : 0;
    }

    void run_effects(Context& x, std::vector<float>& sound, std::uint32_t frames, bool silent) {
        struct Turn { Ptr object; bool enabled, in_place; Dword in, out; };
        std::vector<Turn> turns;
        Dword widest = channels;
        for (const auto& e : effects) {
            turns.push_back({Ptr::add(x, e.object.get()), e.enabled, e.in_place, e.in, e.out});
            widest = std::max(widest, e.out);
        }
        // Two areas of sound and the descriptions of both, on boundaries of 16 bytes.
        const auto area = (std::size_t{widest} * frames * 4 + 15) & ~std::size_t{15};
        const Scratch memory(x, 2 * area + 48);
        Va in = (memory + 15) & ~Va{15}, out = in + area;
        const auto about = in + 2 * area;
        x.memory.write(in, sound.data(), sound.size() * 4);
        Dword state = silent ? xapo::buffer_silent : xapo::buffer_valid;
        for (const auto& t : turns) {
            const auto to = t.in_place ? in : out;
            const auto describe = [&](Va at, Va data) {
                x.memory.write(at, data);
                x.memory.write(at + 8, std::array<Dword, 2>{state, frames});
            };
            describe(about, in);
            describe(about + 16, to);
            x.invoke(t.object.get(), xapo::process, 1, about, 1, about + 16, t.enabled);
            state = x.memory.read<Dword>(about + 24);
            if (!t.in_place) std::swap(in, out);
        }
        const auto wide = turns.empty() ? channels : turns.back().out;
        sound.assign(std::size_t{frames} * wide, 0);
        if (state == xapo::buffer_valid) x.memory.read(in, sound.data(), sound.size() * 4);
    }
    // Filter, effects and volume, then on to the other voices.
    void finish(Context& x, std::vector<float> sound, std::uint32_t frames, bool silent) {
        run_filter(filter, states, sound, channels);
        if (!effects.empty()) run_effects(x, sound, frames, silent);
        const auto wide = sound.size() / std::max(1u, frames);
        for (std::size_t i = 0; i < sound.size(); ++i) sound[i] *= volume * (levels.empty() ? 1 : levels[i % wide % levels.size()]);
        if (kind == Kind::master) return output(x, sound, Dword(wide));
        for (auto& s : sends) {
            const auto to = s.to.lock();
            if (!to || to->mix.empty() || s.matrix.size() != wide * to->channels) continue;
            auto part = mix_sound(sound, Dword(wide), to->channels, s.matrix);
            if (s.filtered) run_filter(s.filter, s.states, part, to->channels);
            const auto wanted = to->mix.size() / to->channels;
            if (wanted != frames) part = stretch(part, frames, wanted, to->channels, s.last);
            for (std::size_t i = 0; i < part.size(); ++i) to->mix[i] += part[i];
            to->heard = to->heard || !silent;
        }
    }
    static std::vector<float> stretch(std::span<const float> in, std::size_t from, std::size_t to, Dword channels, std::vector<float>& last) {
        last.resize(channels);
        std::vector<float> all(last);
        all.insert(all.end(), in.begin(), in.end());
        std::vector<float> out(to * channels);
        for (std::size_t i = 0; i < to; ++i) {
            const auto at = double(i) * double(from) / double(to);
            const auto k = std::size_t(at);
            for (Dword c = 0; c < channels; ++c) {
                const auto a = all[k * channels + c];
                out[i * channels + c] = a + float(at - double(k)) * (all[(k + 1) * channels + c] - a);
            }
        }
        last.assign(all.end() - channels, all.end());
        return out;
    }
    void output(Context& x, std::span<const float> sound, Dword wide) {
        if (!heard && std::ranges::none_of(sound, [](float v) { return v != 0; })) return;
        const auto both = wide == 2 ? std::vector(sound.begin(), sound.end()) : mix_sound(sound, wide, 2, default_matrix(wide, 2));
        std::vector<Frame> pcm16(both.size() / 2);
        const auto round = [](float v) { return std::int16_t(std::lrint(std::clamp(double(v) * 32768, -32768.0, 32767.0))); };
        for (std::size_t i = 0; i < pcm16.size(); ++i) pcm16[i] = {round(both[2 * i]), round(both[2 * i + 1])};
        x.core.state<AudioOutput>().play(pcm16);
    }

    // ---- The graph -----------------------------------------------------

    Dword connect(Context& x, Va list) {
        std::vector<Send> made;
        if (list) {
            const auto count = x.memory.read<Dword>(list);
            const auto at = x.memory.read<Va>(list + 4);
            if (!old() && !count != !at) return xa_invalid_call;
            if (kind == Kind::master && count) return xa_invalid_call;
            for (Dword i = 0; i < count; ++i) {
                const auto how = x.memory.read<Dword>(at + 12 * i);
                const auto to = x.core.as<Voice>(x.memory.read<Va>(at + 12 * i + 4));
                if (!to || to->engine != engine || to->kind == Kind::source || to.get() == this) return xa_invalid_call;
                if (!old() && kind == Kind::submix && to->kind == Kind::submix && to->stage <= stage) return xa_invalid_call;
                if (!made.empty() && made.front().to.lock()->rate != to->rate) return xa_invalid_call;
                Send s;
                s.to = to;
                s.filtered = how & 0x80; // XAUDIO2_SEND_USEFILTER
                made.push_back(std::move(s));
            }
        } else if (kind != Kind::master) {
            const auto to = master();
            if (!to) return xa_invalid_call;
            Send s;
            s.to = to;
            made.push_back(std::move(s));
        }
        sends = std::move(made);
        fit_matrices();
        return s_ok;
    }
    std::shared_ptr<Voice> master() const;
    void fit_matrices() {
        for (auto& s : sends)
            if (const auto to = s.to.lock(); to && s.matrix.size() != std::size_t{output_channels()} * to->channels)
                s.matrix = default_matrix(output_channels(), to->channels);
        if (levels.size() != output_channels()) levels.assign(output_channels(), 1);
    }
    void drop_effects(Context& x) {
        const auto gone = std::exchange(effects, {});
        for (const auto& e : gone) x.invoke(e.object.get(), xapo::unlock_for_process);
    }
    Dword chain(Context& x, Va list) {
        std::vector<Effect> made;
        const auto undo = [&](Dword hr) {
            for (const auto& e : made) x.invoke(e.object.get(), xapo::unlock_for_process);
            return hr;
        };
        const auto count = list ? x.memory.read<Dword>(list) : 0;
        const auto at = list ? x.memory.read<Va>(list + 4) : 0;
        if (list && (!count || !at)) return xa_invalid_call;
        Wave in;
        in.tag = tag_float;
        in.bits = 32;
        in.rate = kind == Kind::source ? output_rate() : rate;
        const auto shape = [&](Dword n) {
            in.channels = Word(n);
            in.align = Word(4 * n);
            in.average = in.rate * in.align;
            return in.bytes();
        };
        auto wide = channels;
        for (Dword i = 0; i < count; ++i) {
            struct { Va object; Dword enabled, channels; } d = x.memory.read<decltype(d)>(at + 16 * i);
            if (!d.object || !d.channels || d.channels > 64) return undo(xa_invalid_call);
            Effect e;
            e.object = x.query(d.object, old() ? xapo::iid_xapo_27 : xapo::iid_xapo);
            if (!e.object) return undo(xa_invalid_call);
            e.parameters = x.query(d.object, old() ? xapo::iid_parameters_27 : xapo::iid_parameters);
            e.enabled = d.enabled;
            e.in = wide;
            e.out = d.channels;
            const Scratch cells(x, 160);
            const Va from = cells + 32, to = cells + 96;
            const auto a = shape(e.in), b = shape(e.out);
            x.memory.write(from, a.data(), a.size());
            x.memory.write(to, b.data(), b.size());
            Dword how{};
            if (!failed(Dword(x.invoke(e.object.get(), xapo::get_registration, cells)))) {
                const auto about = x.memory.read<Va>(cells);
                if (about) how = x.memory.read<Dword>(about + xapo::registration_flags), x.task_free(about);
            }
            e.in_place = e.in == e.out && how & (xapo::flag_in_place | xapo::flag_only_in_place);
            for (const auto& [slot, own, other] : {std::array{Va{xapo::is_input_supported}, from, to}, std::array{Va{xapo::is_output_supported}, to, from}}) {
                x.memory.write(cells, Va{0});
                const auto hr = Dword(x.invoke(e.object.get(), unsigned(slot), other, own, cells));
                if (const auto offer = x.memory.read<Va>(cells)) x.task_free(offer);
                if (hr) return undo(failed(hr) ? hr : xapo::e_format);
            }
            const auto frames = Dword((in.rate + passes_per_second - 1) / passes_per_second);
            x.memory.write(cells, from);
            x.memory.write(cells + 8, frames);
            x.memory.write(cells + 16, to);
            x.memory.write(cells + 24, frames);
            if (const auto hr = Dword(x.invoke(e.object.get(), xapo::lock_for_process, 1, cells, 1, cells + 16)); failed(hr)) return undo(hr);
            wide = e.out;
            made.push_back(std::move(e));
        }
        drop_effects(x);
        effects = std::move(made);
        fit_matrices();
        return s_ok;
    }
    // The send to a voice, or the only one for null.
    Send* send_to(Context& x, Va voice) {
        if (!voice) return sends.size() == 1 ? &sends.front() : nullptr;
        const auto to = x.core.as<Voice>(voice);
        for (auto& s : sends) if (to && s.to.lock() == to) return &s;
        return nullptr;
    }

    // Changes the voice now, or when the program commits the set.
    template<class F> Va change(Context& x, Dword set, F apply);

    // ---- IXAudio2Voice -------------------------------------------------

    Va GetVoiceDetails(Context& x) {
        const auto active = flags;
        if (old()) x.put(1, std::array{flags, channels, rate});
        else x.put(1, std::array{flags, active, channels, rate});
        return s_ok;
    }
    Va SetOutputVoices(Context& x);
    Va SetEffectChain(Context& x);
    Va EnableEffect(Context& x) { return enable(x, true); }
    Va DisableEffect(Context& x) { return enable(x, false); }
    Va enable(Context& x, bool on) {
        const auto i = x.u32(1);
        if (i >= effects.size()) return xa_invalid_call;
        return change(x, x.u32(2), [i, on](Context&, Voice& v) { if (i < v.effects.size()) v.effects[i].enabled = on; });
    }
    Va GetEffectState(Context& x) {
        if (x.u32(1) < effects.size()) x.put(2, Dword(effects[x.u32(1)].enabled));
        return s_ok;
    }
    Va SetEffectParameters(Context& x) {
        const auto i = x.u32(1);
        if (i >= effects.size() || !effects[i].parameters || !x.arg(2)) return xa_invalid_call;
        return change(x, x.u32(4), [i, data = read_array<Byte>(x.memory, x.arg(2), x.u32(3))](Context& x, Voice& v) {
            if (i >= v.effects.size()) return;
            const auto to = Ptr::add(x, v.effects[i].parameters.get());
            const Scratch copy(x, std::max<std::size_t>(1, data.size()));
            x.memory.write(copy, data.data(), data.size());
            x.invoke(to.get(), xapo::set_parameters, copy, data.size());
        });
    }
    Va GetEffectParameters(Context& x) {
        const auto i = x.u32(1);
        if (i >= effects.size() || !effects[i].parameters || !x.arg(2)) return xa_invalid_call;
        const auto from = Ptr::add(x, effects[i].parameters.get());
        x.invoke(from.get(), xapo::get_parameters, x.arg(2), x.u32(3));
        return s_ok;
    }
    static std::optional<Filter> read_filter(Context& x, Va at) {
        if (!at) return {};
        const auto f = x.memory.read<Filter>(at);
        const bool good = f.type <= 5 && f.frequency >= 0 && f.frequency <= 1 && (f.type >= 4 || (f.one_over_q > 0 && f.one_over_q <= 1.5f));
        return good ? std::optional(f) : std::nullopt;
    }
    bool filters() const { return flags & 8; } // XAUDIO2_VOICE_USEFILTER
    Va SetFilterParameters(Context& x) {
        const auto f = read_filter(x, x.arg(1));
        if (!f || !filters()) return xa_invalid_call;
        return change(x, x.u32(2), [f](Context&, Voice& v) { v.filter = *f; });
    }
    Va GetFilterParameters(Context& x) { return x.put(1, filter), s_ok; }
    Va SetOutputFilterParameters(Context& x) {
        const auto* s = send_to(x, x.arg(1));
        const auto f = read_filter(x, x.arg(2));
        if (!f || !s || !s->filtered) return xa_invalid_call;
        return change(x, x.u32(3), [f, to = s->to](Context&, Voice& v) {
            for (auto& s : v.sends) if (s.to.lock() == to.lock()) s.filter = *f;
        });
    }
    Va GetOutputFilterParameters(Context& x) {
        if (const auto* s = send_to(x, x.arg(1))) x.put(2, s->filter);
        return s_ok;
    }
    Va SetVolume(Context& x) {
        const auto wanted = x.call.fp<float>(1);
        if (!(std::abs(wanted) <= 16777216)) return xa_invalid_call;
        return change(x, x.u32(2), [wanted](Context&, Voice& v) { v.volume = wanted; });
    }
    Va GetVolume(Context& x) { return x.put(1, volume), s_ok; }
    Va SetChannelVolumes(Context& x) {
        if (!x.arg(2) || (!old() && x.u32(1) != output_channels())) return xa_invalid_call;
        auto wanted = read_array<float>(x.memory, x.arg(2), std::min(x.u32(1), output_channels()));
        return change(x, x.u32(3), [wanted](Context&, Voice& v) { std::copy_n(wanted.begin(), std::min(wanted.size(), v.levels.size()), v.levels.begin()); });
    }
    Va GetChannelVolumes(Context& x) {
        const auto n = std::min<std::size_t>(x.u32(1), levels.size());
        if (x.arg(2)) x.memory.write(x.arg(2), levels.data(), 4 * n);
        return s_ok;
    }
    Va SetOutputMatrix(Context& x) {
        const auto* s = send_to(x, x.arg(1));
        const auto to = s ? s->to.lock() : nullptr;
        if (!to || !x.arg(4) || x.u32(2) != output_channels() || x.u32(3) != to->channels) return xa_invalid_call;
        auto wanted = read_array<float>(x.memory, x.arg(4), std::size_t{x.u32(2)} * x.u32(3));
        return change(x, x.u32(5), [wanted, to = s->to](Context&, Voice& v) {
            for (auto& s : v.sends) if (s.to.lock() == to.lock() && s.matrix.size() == wanted.size()) s.matrix = wanted;
        });
    }
    Va GetOutputMatrix(Context& x) {
        const auto* s = send_to(x, x.arg(1));
        if (!s || !x.arg(4) || std::size_t{x.u32(2)} * x.u32(3) != s->matrix.size()) return xa_invalid_call;
        x.memory.write(x.arg(4), s->matrix.data(), 4 * s->matrix.size());
        return s_ok;
    }
    Va DestroyVoice(Context& x);
    Va GetChannelMask(Context& x) {
        static constexpr Dword masks[] = {0, 4, 3, 0xb, 0x33, 0x607, 0x60f, 0x70f, 0x63f};
        return x.put(1, channels < std::size(masks) ? masks[channels] : 0) ? s_ok : e_pointer;
    }

    // ---- IXAudio2SourceVoice -------------------------------------------

    Va Start(Context& x);
    Va Stop(Context& x) {
        return change(x, x.u32(2), [tails = bool(x.u32(1) & 0x20)](Context&, Voice& v) { v.running = false, v.tails = tails; });
    }
    Va SubmitSourceBuffer(Context& x) {
        if (!x.arg(1)) return xa_invalid_call;
        struct Raw { Dword flags, bytes; std::array<Dword, 2> data; Dword begin, length, loop_begin, loop_length, loops; std::array<Dword, 2> context; };
        static_assert(sizeof(Raw) == 44);
        const auto r = x.memory.read<Raw>(x.arg(1));
        const auto address = [](const std::array<Dword, 2>& v) { return v[0] | Va{v[1]} << 32; };
        Buffer b;
        b.flags = r.flags;
        b.data = address(r.data);
        b.context = address(r.context);
        b.frames = r.bytes / format.align * block_frames();
        b.begin = b.at = r.begin;
        b.end = r.length ? r.begin + r.length : b.frames;
        if (!b.data || !b.frames || b.begin >= b.end || b.end > b.frames || r.loops > 255 || queue.size() >= 64) return xa_invalid_call;
        if (r.loops) {
            b.loop_begin = r.loop_begin;
            b.loop_end = r.loop_length ? r.loop_begin + r.loop_length : b.end;
            const bool good = b.loop_begin < b.end && b.loop_end <= b.end && b.loop_end > b.begin;
            if (!good && !old()) return xa_invalid_call;
            // Version 2.7 plays such a buffer to the end of the loop first,
            // or leaves out a loop it never gets to.
            if (b.loop_begin < b.loop_end && b.loop_end <= b.frames && b.loop_end > b.begin && b.loop_begin < b.end) b.loops = r.loops;
        } else if (!old() && (r.loop_begin || r.loop_length)) return xa_invalid_call;
        queue.push_back(std::move(b));
        return s_ok;
    }
    Va FlushSourceBuffers(Context&) {
        const auto keep = running && !queue.empty() && queue.front().started ? 1 : 0;
        for (auto b = queue.begin() + keep; b != queue.end(); ++b) flushed.push_back(b->context);
        queue.erase(queue.begin() + keep, queue.end());
        return s_ok;
    }
    Va Discontinuity(Context&) {
        if (!queue.empty()) queue.back().flags |= 0x40;
        return s_ok;
    }
    Va ExitLoop(Context& x) {
        return change(x, x.u32(1), [](Context&, Voice& v) { if (!v.queue.empty()) v.queue.front().loops = 0; });
    }
    Va GetState(Context& x) {
        if (!x.arg(1)) return s_ok;
        x.memory.write(x.arg(1), queue.empty() ? Va{0} : queue.front().context);
        x.memory.write(x.arg(1) + 8, Dword(queue.size()));
        const bool leave = !old() && x.u32(2) & 0x100; // XAUDIO2_VOICE_NOSAMPLESPLAYED
        x.memory.write(x.arg(1) + 12, leave ? std::uint64_t{0} : played);
        return s_ok;
    }
    Va SetFrequencyRatio(Context& x) {
        const auto wanted = x.call.fp<float>(1);
        if (flags & 6 || !(wanted > 0)) return xa_invalid_call; // XAUDIO2_VOICE_NOPITCH, _NOSRC
        return change(x, x.u32(2), [wanted](Context&, Voice& v) { v.ratio = std::clamp(wanted, 1 / 1024.0f, v.highest); });
    }
    Va GetFrequencyRatio(Context& x) { return x.put(1, ratio), s_ok; }
    Va SetSourceSampleRate(Context& x) {
        if (x.u32(1) < 1000 || x.u32(1) > 200000 || (!old() && !queue.empty())) return xa_invalid_call;
        rate = x.u32(1);
        return s_ok;
    }
};

struct Engine : Object {
    const int version; // 7, 8 or 9
    explicit Engine(int v) : version(v) {}

    std::vector<std::shared_ptr<Voice>> voices; // in order of creation
    std::vector<Va> callbacks;
    struct Change { Dword set; std::function<void(Context&)> apply; };
    std::vector<Change> waiting;
    bool ready{}, running{}, looping{}, closed{};
    bool passing{};     // a pass runs, and may be in a callback
    Dword thread{};     // the engine's own
    double origin{};
    std::uint64_t passes{};

    std::vector<const Interface*> interfaces() const override;
    std::shared_ptr<Voice> master() const {
        for (const auto& v : voices) if (v->kind == Kind::master) return v;
        return nullptr;
    }
    // Waits until no pass runs, unless a callback of the pass asks.
    void quiet(Context& x) {
        if (passing && Dword(x.kernel("GetCurrentThreadId")) == thread) return;
        while (passing) x.sleep(1);
    }
    void closing(Context& x) override {
        closed = true;
        running = false;
        quiet(x);
        for (const auto& v : std::exchange(voices, {})) x.core.release(x, *v);
    }

    // ---- Passes --------------------------------------------------------

    std::uint32_t frames_at(Dword rate) const {
        return std::uint32_t((passes + 1) * rate / passes_per_second - passes * rate / passes_per_second);
    }
    void source(Context& x, Voice& v) {
        for (const auto context : std::exchange(v.flushed, {})) v.tell(x, 4, context);
        if (!v.running && !v.tails) return;
        const auto frames = frames_at(v.output_rate());
        std::uint32_t made{};
        std::vector<float> sound;
        if (v.running) {
            v.tell(x, 0, v.bytes_wanted(frames)); // OnVoiceProcessingPassStart
            sound = v.play(x, frames, made);
        } else sound.resize(std::size_t{frames} * v.channels);
        if (made || !v.effects.empty()) v.finish(x, std::move(sound), frames, !made);
        if (v.running) v.tell(x, 1); // OnVoiceProcessingPassEnd
    }
    // After all that send to it.
    void mixer(Context& x, const std::shared_ptr<Voice>& v, const std::vector<std::shared_ptr<Voice>>& all) {
        if (std::exchange(v->done, true)) return;
        for (const auto& o : all) {
            if (o->kind != Kind::submix || o->done) continue;
            if (std::ranges::any_of(o->sends, [&](const auto& s) { return s.to.lock() == v; })) mixer(x, o, all);
        }
        const auto frames = std::uint32_t(v->mix.size() / v->channels);
        if (v->heard || !v->effects.empty() || v->filter.changes()) v->finish(x, std::exchange(v->mix, {}), frames, !v->heard);
    }
    void pass(Context& x) {
        passing = true;
        for (const auto c : std::vector(callbacks)) x.invoke(c, 0); // OnProcessingPassStart
        auto all = voices;
        std::ranges::reverse(all);
        for (const auto& v : all) {
            v->heard = v->done = false;
            if (v->kind != Kind::source) v->mix.assign(std::size_t{frames_at(v->rate)} * v->channels, 0);
        }
        for (const auto& v : all) if (v->kind == Kind::source) source(x, *v);
        for (const auto& v : all) if (v->kind == Kind::submix) mixer(x, v, all);
        for (const auto& v : all) if (v->kind == Kind::master) mixer(x, v, all);
        for (const auto c : std::vector(callbacks)) x.invoke(c, 1); // OnProcessingPassEnd
        ++passes;
        passing = false;
    }
    void loop(Context& x) {
        thread = Dword(x.kernel("GetCurrentThreadId"));
        while (!closed) {
            if (!running || !master()) {
                origin = now_seconds() - double(passes) / passes_per_second;
                x.sleep(5);
                continue;
            }
            const auto due = std::uint64_t(std::max(0.0, (now_seconds() - origin) * passes_per_second));
            if (due <= passes) {
                const auto wait = origin + double(passes + 1) / passes_per_second - now_seconds();
                x.sleep(Dword(std::clamp(std::ceil(wait * 1000), 1.0, 10.0)));
                continue;
            }
            // What was missed in a long stop of the whole process is not made up.
            if (due - passes > passes_per_second) origin += double(due - passes) / passes_per_second - 1;
            pass(x);
            x.settle();
        }
        looping = false;
    }
    void run(Context& x) {
        running = true;
        if (std::exchange(looping, true)) return;
        const auto t = x.spawn([own = std::static_pointer_cast<Engine>(shared_from_this())](Context& x) { own->loop(x); });
        if (!t) looping = false;
        else x.kernel("SetThreadPriority", t, 15);
        x.close(t);
    }

    // ---- IXAudio2 ------------------------------------------------------

    Va GetDeviceCount(Context& x) { return x.put(1, Dword{1}) ? s_ok : xa_invalid_call; }
    Va GetDeviceDetails(Context& x) {
        if (x.u32(1) || !x.arg(2)) return xa_invalid_call;
        const auto out = x.arg(2);
        const std::vector<Byte> zero(1068);
        x.memory.write(out, zero.data(), zero.size());
        put_text(x.memory, out, 256, u"{0.0.0.00000000}.{6d6d7063-0000-4000-8000-000000000001}", true);
        put_text(x.memory, out + 512, 256, u"Transmute Offline PCM", true);
        x.memory.write(out + 1024, Dword{0xf}); // GlobalDefaultDevice
        const auto w = Wave::pcm(2, 44100, 16);
        struct Extensible { Word tag, channels; Dword rate, average; Word align, bits, extra, valid; Dword mask; Guid type; } e{
            tag_extensible, w.channels, w.rate, w.average, w.align, w.bits, 22, w.bits, 3, media_guid(tag_pcm)};
        static_assert(sizeof(Extensible) == 40);
        x.memory.write(out + 1028, e);
        return s_ok;
    }
    Va Initialize(Context& x) {
        if (ready) return xa_invalid_call;
        ready = true;
        run(x);
        return s_ok;
    }
    Va RegisterForCallbacks(Context& x) {
        if (!x.arg(1)) return xa_invalid_call;
        callbacks.push_back(x.arg(1));
        return s_ok;
    }
    Va UnregisterForCallbacks(Context& x) {
        quiet(x);
        if (const auto at = std::ranges::find(callbacks, x.arg(1)); at != callbacks.end()) callbacks.erase(at);
        return s_ok;
    }
    Va create(Context& x, Kind kind, Dword channels, Dword rate, Dword flags, Dword stage, Va sends, Va chain, Va callback = 0,
              const Wave* format = nullptr, float highest = 2) {
        const auto out = x.arg(1);
        if (!out) return xa_invalid_call;
        x.memory.write(out, Va{0});
        if (!ready || !channels || channels > 64 || rate < 1000 || rate > 200000) return xa_invalid_call;
        auto v = std::make_shared<Voice>();
        v->engine = std::static_pointer_cast<Engine>(shared_from_this());
        v->kind = kind;
        v->flags = flags;
        v->channels = channels;
        v->rate = rate;
        v->stage = stage;
        v->callback = callback;
        v->highest = highest;
        if (format) {
            v->format = v->pcm = *format;
            if (format->kind() == tag_adpcm) v->pcm = Wave::pcm(format->channels, format->rate, 16);
        }
        x.core.adopt(v);
        auto hr = kind == Kind::master ? Dword(s_ok) : v->connect(x, sends);
        if (!hr) hr = v->chain(x, chain);
        if (!hr) v->fit_matrices();
        if (hr) {
            x.core.release(x, *v);
            return hr;
        }
        voices.push_back(v);
        return x.give(out, v, voice_face(kind));
    }
    const Interface& voice_face(Kind kind) const;
    Va CreateSourceVoice(Context& x) {
        if (!x.arg(2)) return xa_invalid_call;
        const auto f = Wave::read(x.memory, x.arg(2));
        const auto kind = f.kind();
        const bool pcm = kind == tag_pcm && (f.bits == 8 || f.bits == 16 || f.bits == 24 || f.bits == 32), real = kind == tag_float && f.bits == 32;
        const bool adpcm = kind == tag_adpcm && f.extra.size() >= 32 && (f.extra[0] | f.extra[1]);
        if (!pcm && !real && !adpcm) return xa_invalid_call;
        if (!f.align || (!adpcm && f.align != f.channels * f.bits / 8)) return xa_invalid_call;
        const auto highest = x.call.fp<float>(4);
        if (!(highest >= 1 / 1024.0f && highest <= 1024)) return xa_invalid_call;
        return create(x, Kind::source, f.channels, f.rate, x.u32(3), 0, x.arg(6), x.arg(7), x.arg(5), &f, highest);
    }
    Va CreateSubmixVoice(Context& x) { return create(x, Kind::submix, x.u32(2), x.u32(3), x.u32(4), x.u32(5), x.arg(6), x.arg(7)); }
    Va CreateMasteringVoice(Context& x) {
        if (master()) return xa_invalid_call;
        if (version == 7 && x.u32(5)) return xa_invalid_call;
        return create(x, Kind::master, x.u32(2) ? x.u32(2) : 2, x.u32(3) ? x.u32(3) : 44100, x.u32(4), 0, 0, x.arg(6));
    }
    Va StartEngine(Context& x) {
        if (!ready) return xa_invalid_call;
        run(x);
        return s_ok;
    }
    Va StopEngine(Context& x) {
        running = false;
        quiet(x);
        return s_ok;
    }
    Va CommitChanges(Context& x) {
        std::vector<Change> now, later;
        for (auto& c : std::exchange(waiting, {})) (x.u32(1) == at_once || c.set == x.u32(1) ? now : later).push_back(std::move(c));
        waiting = std::move(later);
        for (const auto& c : now) c.apply(x);
        return s_ok;
    }
    Va GetPerformanceData(Context& x) {
        if (!x.arg(1)) return s_ok;
        std::array<Dword, 16> d{};
        const auto count = [&](Kind k, bool active) {
            return Dword(std::ranges::count_if(voices, [&](const auto& v) { return v->kind == k && (!active || v->running); }));
        };
        d[7] = 441; // the latency, one pass
        d[9] = count(Kind::source, true);
        d[10] = count(Kind::source, false);
        d[11] = count(Kind::submix, false);
        return x.put(1, d), s_ok;
    }
    Va SetDebugConfiguration(Context&) { return s_ok; }

    // ---- IXAudio2Extension
    Va GetProcessingQuantum(Context& x) { return x.put(1, Dword{1}), x.put(2, Dword{passes_per_second}), s_ok; }
    Va GetProcessor(Context& x) { return x.put(1, Dword{1}), s_ok; }
};

Dword Voice::output_rate() const {
    for (const auto& s : sends) if (const auto to = s.to.lock()) return to->rate;
    if (const auto m = master(); m && kind == Kind::source) return m->rate;
    return rate;
}
bool Voice::old() const { return engine->version == 7; }
std::shared_ptr<Voice> Voice::master() const { return engine->master(); }

template<class F> Va Voice::change(Context& x, Dword set, F apply) {
    if (set == at_once) apply(x, *this);
    else engine->waiting.push_back({set, [weak = self(), apply](Context& x) { if (const auto v = weak.lock()) apply(x, *v); }});
    return s_ok;
}
Va Voice::SetOutputVoices(Context& x) { return connect(x, x.arg(1)); }
Va Voice::SetEffectChain(Context& x) {
    engine->quiet(x);
    return chain(x, x.arg(1));
}
Va Voice::Start(Context& x) {
    if (x.u32(1)) return xa_invalid_call;
    return change(x, x.u32(2), [](Context&, Voice& v) { v.running = true; });
}
Va Voice::DestroyVoice(Context& x) {
    const auto own = std::static_pointer_cast<Voice>(shared_from_this());
    const auto e = engine;
    e->quiet(x);
    // Not while others send to it.
    for (const auto& v : e->voices)
        if (std::ranges::any_of(v->sends, [&](const auto& s) { return s.to.lock() == own; })) return s_ok;
    if (!std::erase(e->voices, own)) return s_ok;
    running = tails = false;
    queue.clear();
    callback = 0;
    x.core.release(x, *this);
    return s_ok;
}

#define VOICE(m) MEDIA_METHOD(Voice, m)
constexpr Method voice_methods[] = {
    VOICE(GetVoiceDetails), VOICE(SetOutputVoices), VOICE(SetEffectChain), VOICE(EnableEffect), VOICE(DisableEffect), VOICE(GetEffectState),
    VOICE(SetEffectParameters), VOICE(GetEffectParameters), VOICE(SetFilterParameters), VOICE(GetFilterParameters),
    VOICE(SetOutputFilterParameters), VOICE(GetOutputFilterParameters), VOICE(SetVolume), VOICE(GetVolume), VOICE(SetChannelVolumes),
    VOICE(GetChannelVolumes), VOICE(SetOutputMatrix), VOICE(GetOutputMatrix), VOICE(DestroyVoice),
};
constexpr Method source_methods[] = {
    VOICE(Start), VOICE(Stop), VOICE(SubmitSourceBuffer), VOICE(FlushSourceBuffers), VOICE(Discontinuity), VOICE(ExitLoop), VOICE(GetState),
    VOICE(SetFrequencyRatio), VOICE(GetFrequencyRatio), VOICE(SetSourceSampleRate),
};
constexpr Method master_methods[] = {VOICE(GetChannelMask)};
constexpr Interface voice_type{"IXAudio2Voice", null_guid, nullptr, voice_methods, true};
constexpr Interface source_type{"IXAudio2SourceVoice", null_guid, &voice_type, source_methods, true};
constexpr Interface master_type{"IXAudio2MasteringVoice", null_guid, &voice_type, master_methods, true};
#define ENGINE(m) MEDIA_METHOD(Engine, m)
constexpr Method engine_methods[] = {
    ENGINE(RegisterForCallbacks), ENGINE(UnregisterForCallbacks), ENGINE(CreateSourceVoice), ENGINE(CreateSubmixVoice), ENGINE(CreateMasteringVoice),
    ENGINE(StartEngine), ENGINE(StopEngine), ENGINE(CommitChanges), ENGINE(GetPerformanceData), ENGINE(SetDebugConfiguration),
};
constexpr Method device_methods[] = {ENGINE(GetDeviceCount), ENGINE(GetDeviceDetails), ENGINE(Initialize)};
constexpr Method extension_methods[] = {ENGINE(GetProcessingQuantum), ENGINE(GetProcessor)};
constexpr Interface device_type{"IXAudio27Devices", null_guid, nullptr, device_methods}; // only the first part of the next
constexpr Interface engine27_type{"IXAudio2", guid(0x8bcf1f58, 0x9fe7, 0x4583, {0x8a, 0xc6, 0xe2, 0xad, 0xc4, 0x65, 0xc8, 0xbb}), &device_type, engine_methods};
constexpr Interface engine28_type{"IXAudio2", guid(0x60d8dac8, 0x5aa1, 0x4e8e, {0xb5, 0x97, 0x2f, 0x5e, 0x28, 0x83, 0xd4, 0x84}), nullptr, engine_methods};
constexpr Interface engine29_type{"IXAudio2", guid(0x2b02e3cf, 0x2e0b, 0x4ec3, {0xbe, 0x45, 0x1b, 0x2a, 0x3f, 0xe7, 0x21, 0x0d}), nullptr, engine_methods};
constexpr Interface extension_type{"IXAudio2Extension", guid(0x84ac29bb, 0xd619, 0x44d2, {0xb1, 0x97, 0xe4, 0xac, 0xf7, 0xdf, 0x3e, 0xd6}), nullptr, extension_methods};

std::vector<const Interface*> Voice::interfaces() const { return {&engine->voice_face(kind)}; }
std::vector<const Interface*> Engine::interfaces() const {
    if (version == 7) return {&engine27_type};
    if (version == 8) return {&engine28_type};
    return {&engine29_type, &extension_type};
}
const Interface& Engine::voice_face(Kind kind) const {
    if (kind == Kind::source) return source_type;
    return kind == Kind::master && version > 7 ? master_type : voice_type;
}

template<int version> Va XAudio2Create(Context& x) {
    if (!x.arg(0)) return e_invalid_arg;
    x.put(0, Va{0});
    const auto e = x.core.make<Engine>(version);
    e->ready = true;
    e->run(x);
    return x.give(x.arg(0), e, version == 8 ? engine28_type : engine29_type);
}

constexpr Class classes[] = {
    // XAudio2 2.7 and its version for debugging
    {guid(0x5a508685, 0xa254, 0x4fba, {0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf}),
     [](Context& x) -> std::shared_ptr<Object> { return x.core.make<Engine>(7); }, false},
    {guid(0xdb05ea35, 0x0329, 0x4d4b, {0xa5, 0x3a, 0x6d, 0xea, 0xd0, 0x3d, 0x38, 0x52}),
     [](Context& x) -> std::shared_ptr<Object> { return x.core.make<Engine>(7); }, false},
};
Va DllGetClassObject(Context& x) { return class_object(x, classes); }
Va DllCanUnloadNow(Context&) { return s_false; }

} // namespace

std::span<const Export> xaudio2_exports() {
    static constexpr Export exports[] = {
        {"xaudio2_7.dll", "DllGetClassObject", DllGetClassObject}, {"xaudio2_7.dll", "DllCanUnloadNow", DllCanUnloadNow},
        {"xaudio2_8.dll", "XAudio2Create", XAudio2Create<8>, 1}, {"xaudio2_8.dll", "XAudio2CreateWithVersionInfo", XAudio2Create<8>, 7},
        {"xaudio2_9.dll", "XAudio2Create", XAudio2Create<9>, 1}, {"xaudio2_9.dll", "XAudio2CreateWithVersionInfo", XAudio2Create<9>, 7},
    };
    return exports;
}
std::span<const Class> xaudio2_classes() { return classes; }

} // namespace transmute::win64::media
