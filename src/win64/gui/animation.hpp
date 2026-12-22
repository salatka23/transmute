#pragma once

#include "win64/gui/control.hpp"

#include <cstring>

namespace transmute::win64::controls {

// The silent AVI clips an animation control accepts: one video stream of
// uncompressed or RLE8 frames. RIFF and the AVI chunks follow the
// "AVI RIFF File Reference" and BI_RLE8 "Bitmap Compression" on Microsoft
// Learn.
struct Clip {
    int width{}, height{};
    Word interval{100}; // milliseconds
    std::vector<std::vector<Color>> frames;

    using Bytes = std::span<const std::uint8_t>;
    template<class T> static T get(Bytes b, std::size_t at) {
        T value{};
        if (at + sizeof(T) <= b.size()) std::memcpy(&value, b.data() + at, sizeof(T));
        return value;
    }
    // Calls visit(id, data) for every chunk; a list is entered as its type.
    template<class Visit> static void walk(Bytes b, Visit&& visit) {
        for (std::size_t at = 0; at + 8 <= b.size();) {
            const auto id = get<Word>(b, at), size = get<Word>(b, at + 4);
            const auto length = std::min<std::size_t>(size, b.size() - at - 8);
            visit(id, b.subspan(at + 8, length));
            at += 8 + length + (length & 1);
        }
    }
    static constexpr Word tag(const char (&s)[5]) {
        return Word(std::uint8_t(s[0])) | Word(std::uint8_t(s[1])) << 8 | Word(std::uint8_t(s[2])) << 16 | Word(std::uint8_t(s[3])) << 24;
    }

    static std::optional<Clip> parse(Bytes b) {
        if (b.size() < 12 || get<Word>(b, 0) != tag("RIFF") || get<Word>(b, 8) != tag("AVI ")) return {};
        Clip clip;
        std::vector<Color> palette;
        int bits{};
        Word compression{};
        bool sound{}, video{}, bad{};
        std::vector<std::uint8_t> indexed; // what an RLE8 frame changes
        auto frame = [&](Bytes data) {
            if (bad || !clip.width || clip.frames.size() >= 10000) return;
            const auto area = std::size_t(clip.width) * clip.height;
            std::vector<Color> pixels(area);
            const auto stride = (std::size_t(clip.width) * bits + 31) / 32 * 4;
            const bool raw = compression == 0;
            if (bits == 8) {
                indexed.resize(area);
                if (raw) {
                    if (data.size() >= stride * clip.height)
                        for (int y = 0; y < clip.height; ++y)
                            std::memcpy(&indexed[std::size_t(clip.height - 1 - y) * clip.width], data.data() + y * stride, clip.width);
                } else rle8(data, clip.width, clip.height, indexed);
                for (std::size_t i = 0; i < area; ++i) pixels[i] = indexed[i] < palette.size() ? palette[indexed[i]] : 0;
            } else if (data.size() >= stride * clip.height) {
                for (int y = 0; y < clip.height; ++y)
                    for (int x = 0; x < clip.width; ++x) {
                        const auto* p = data.data() + y * stride + x * std::size_t(bits / 8);
                        pixels[std::size_t(clip.height - 1 - y) * clip.width + x] = p[2] | p[1] << 8 | p[0] << 16;
                    }
            }
            clip.frames.push_back(std::move(pixels));
        };
        auto list = [&](auto&& self, Word id, Bytes data) -> void {
            if (id == tag("LIST") && data.size() >= 4) {
                walk(data.subspan(4), [&](Word inner, Bytes part) { self(self, inner, part); });
            } else if (id == tag("avih")) {
                if (const auto micro = get<Word>(data, 0)) clip.interval = std::max(1u, micro / 1000);
            } else if (id == tag("strh")) {
                video = get<Word>(data, 0) == tag("vids");
                sound |= get<Word>(data, 0) == tag("auds");
            } else if (id == tag("strf") && video) {
                clip.width = get<int>(data, 4);
                clip.height = get<int>(data, 8);
                bits = get<std::uint16_t>(data, 14);
                compression = get<Word>(data, 16);
                if (compression == tag("mrle") || compression == tag("MRLE")) compression = 1;
                bad = clip.width <= 0 || clip.height <= 0 || clip.width > 4096 || clip.height > 4096 ||
                      !(compression == 0 ? bits == 8 || bits == 24 || bits == 32 : compression == 1 && bits == 8);
                if (bits == 8) {
                    const auto used = get<Word>(data, 32), count = used ? std::min(used, 256u) : 256u;
                    for (Word i = 0; i < count; ++i) {
                        const auto c = get<Word>(data, get<Word>(data, 0) + 4 * i);
                        palette.push_back((c >> 16 & 0xff) | (c & 0xff00) | (c & 0xff) << 16);
                    }
                }
            } else if ((id >> 16) == ('d' | 'b' << 8) || (id >> 16) == ('d' | 'c' << 8)) frame(data);
        };
        walk(b.subspan(12), [&](Word id, Bytes data) { list(list, id, data); });
        if (bad || sound || clip.frames.empty()) return {};
        return clip;
    }

    static void rle8(Bytes data, int width, int height, std::vector<std::uint8_t>& out) {
        int x = 0, y = height - 1; // the first line is the bottom one
        auto put = [&](std::uint8_t value) {
            if (x < width && y >= 0) out[std::size_t(y) * width + x] = value;
            ++x;
        };
        for (std::size_t i = 0; i + 1 < data.size();) {
            const int count = data[i], value = data[i + 1];
            i += 2;
            if (count) { for (int j = 0; j < count; ++j) put(std::uint8_t(value)); continue; }
            if (value == 0) { x = 0; --y; }
            else if (value == 1) return;
            else if (value == 2) {
                if (i + 1 >= data.size()) return;
                x += data[i];
                y -= data[i + 1];
                i += 2;
            } else {
                for (int j = 0; j < value && i + j < data.size(); ++j) put(data[i + j]);
                i += std::size_t(value + (value & 1));
            }
            if (x > 1 << 20 || y < -(1 << 20)) return;
        }
    }
};

// SysAnimate32, after the Microsoft Learn ACM_* and ACS_* reference.
class Animation : public Control {
    enum : Word { center = 1, transparent = 2, auto_play = 4 };
    std::optional<Clip> clip_;
    int frame_{}, from_{}, to_{-1}, repeats_{};
    bool playing_{};

    int last() const { return to_ < 0 ? int(clip_->frames.size()) - 1 : std::min(to_, int(clip_->frames.size()) - 1); }
    void stop(Host& h) {
        if (!std::exchange(playing_, false)) return;
        h.timer(1, 0);
        h.command(2); // ACN_STOP
    }
    Va play(Host& h, int repeats, int from, int to) {
        if (!clip_) return 0;
        stop(h);
        if (h.gone()) return 0;
        from_ = std::clamp(from, 0, int(clip_->frames.size()) - 1);
        to_ = to;
        repeats_ = repeats;
        frame_ = from_;
        playing_ = repeats != 0;
        h.invalidate();
        if (playing_) {
            h.timer(1, clip_->interval);
            h.command(1); // ACN_START
        }
        return 1;
    }
    Va open(Host& h, Va module, Va name, bool wide) {
        stop(h);
        clip_.reset();
        frame_ = 0;
        h.invalidate();
        if (!name) return 1; // closes the clip
        auto bytes = h.resource(module ? module : h.instance(), name, u"AVI", wide);
        if (bytes.empty() && name > 0xffff)
            bytes = h.file(wide ? h.c.wide(name, 32767) : [&] { auto s = h.c.narrow(name, 32767); return std::u16string(s.begin(), s.end()); }());
        if (bytes.empty()) return 0;
        clip_ = Clip::parse(bytes);
        if (!clip_) return 0;
        if (!(h.style() & center)) h.resize(clip_->width, clip_->height);
        if (h.style() & auto_play) play(h, -1, 0, -1);
        return 1;
    }

public:
    std::optional<Va> message(Host& h, Word id, Va w, Va l) override {
        switch (id) {
        case 2: clip_.reset(); playing_ = false; return 0;
        case 5: h.invalidate(); return 0;
        case 0x84: return Va(-1); // WM_NCHITTEST: HTTRANSPARENT
        case 0x113: {
            if (w != 1) return {};
            if (!playing_ || !clip_) return 0;
            if (++frame_ > last()) {
                if (repeats_ > 0 && --repeats_ == 0) { frame_ = last(); stop(h); return 0; }
                frame_ = from_;
            }
            h.invalidate();
            return 0;
        }
        case 0x464: case 0x467: return open(h, w, l, id == 0x467);
        case 0x465: return play(h, int(w), low_word(l), high_word(l));
        case 0x466: if (!clip_) return 0; stop(h); return 1;
        case 0x468: return playing_;
        default: return {};
        }
    }
    void draw(Host& h) override {
        const auto colors = h.colors(0x138);
        if (h.gone()) return;
        auto& canvas = h.canvas();
        const auto area = h.area();
        canvas.fill(area, colors.ground);
        if (clip_) {
            auto pixels = clip_->frames[std::size_t(std::clamp(frame_, 0, int(clip_->frames.size()) - 1))];
            // The first pixel of the clip is its transparent colour.
            if (h.style() & transparent) {
                const auto key = clip_->frames[0][0];
                for (auto& p : pixels) if (p == key) p = colors.ground;
            }
            const int left = h.style() & center ? (area.right - clip_->width) / 2 : 0;
            const int top = h.style() & center ? (area.bottom - clip_->height) / 2 : 0;
            for (int y = 0; y < clip_->height; ++y) {
                const int from = std::max(0, -left), to = std::min(clip_->width, area.right - left);
                if (top + y < 0 || top + y >= area.bottom || from >= to) continue;
                canvas.write({left + from, top + y, left + to, top + y + 1},
                             std::span(pixels).subspan(std::size_t(y) * clip_->width + from, std::size_t(to - from)));
            }
        }
        canvas.present();
    }
};

} // namespace transmute::win64::controls
