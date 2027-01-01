#include "win64/media/h264.hpp"

#include <algorithm>

namespace transmute::win64::media::h264 {
namespace {

// Bits of a unit, without the emulation prevention bytes.
class Bits {
    std::vector<Byte> data_;
    std::size_t at_{};
public:
    explicit Bits(std::span<const Byte> unit, std::size_t limit = SIZE_MAX) {
        data_.reserve(std::min(unit.size(), limit));
        for (std::size_t i = 0; i < unit.size() && data_.size() < limit; ++i) {
            if (i >= 2 && unit[i] == 3 && !unit[i - 1] && !unit[i - 2]) continue;
            data_.push_back(unit[i]);
        }
    }
    bool over() const { return at_ > data_.size() * 8; }
    unsigned bit() {
        const auto i = at_++;
        return i / 8 < data_.size() ? data_[i / 8] >> (7 - i % 8) & 1 : 0;
    }
    unsigned bits(unsigned count) {
        unsigned v = 0;
        while (count--) v = v << 1 | bit();
        return v;
    }
    unsigned ue() {
        unsigned zeros = 0;
        while (zeros < 32 && !over() && !bit()) ++zeros;
        return zeros >= 32 ? ~0u : (1u << zeros) - 1 + bits(zeros);
    }
    int se() {
        const auto v = ue();
        return v & 1 ? int(v / 2 + 1) : -int(v / 2);
    }
};

void skip_scaling_list(Bits& b, unsigned size) {
    int last = 8, next = 8;
    for (unsigned i = 0; i < size && !b.over(); ++i) {
        if (next) next = (last + b.se() + 256) % 256;
        if (next) last = next;
    }
}

// The most pictures a decoder has to keep at a level (table A-1).
unsigned most_pictures(const Sps& s) {
    constexpr std::pair<unsigned, unsigned> limits[] = {{10, 396}, {11, 900}, {20, 2376}, {21, 4752}, {30, 8100}, {31, 18000}, {32, 20480},
                                                        {41, 32768}, {42, 34816}, {50, 110400}, {52, 184320}, {255, 696320}};
    const auto size = s.width / 16 * (s.height / 16);
    for (const auto& [level, blocks] : limits)
        if (s.level <= level) return std::clamp(blocks / std::max(1u, size), 1u, 16u);
    return 16;
}

} // namespace

std::optional<Sps> Sps::parse(std::span<const Byte> unit) {
    if (unit.size() < 5 || (unit[0] & 31) != 7) return {};
    Bits b(unit.subspan(1));
    Sps s;
    s.profile = b.bits(8);
    s.constraints = b.bits(8);
    s.level = b.bits(8);
    s.id = b.ue();
    constexpr unsigned high[] = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
    if (std::ranges::find(high, s.profile) != std::end(high)) {
        s.chroma = b.ue();
        if (s.chroma == 3) s.separate_planes = b.bit();
        b.ue();
        b.ue();
        b.bit();
        if (b.bit())
            for (unsigned i = 0; i < (s.chroma == 3 ? 12 : 8); ++i)
                if (b.bit()) skip_scaling_list(b, i < 6 ? 16 : 64);
    }
    s.frame_num_bits = b.ue() + 4;
    s.order_type = b.ue();
    if (s.order_type == 0) s.order_bits = b.ue() + 4;
    else if (s.order_type == 1) {
        s.delta_always_zero = b.bit();
        s.offset_for_non_reference = b.se();
        s.offset_top_bottom = b.se();
        const auto count = b.ue();
        if (count > 255) return {};
        for (unsigned i = 0; i < count; ++i) s.offsets.push_back(b.se());
    }
    s.references = b.ue();
    b.bit();
    const auto across = b.ue() + 1, units = b.ue() + 1;
    s.frames_only = b.bit();
    if (s.id > 31 || s.frame_num_bits > 16 || s.order_type > 2 || s.order_bits > 16 || across > 1024 || units > 1024 || s.chroma > 3) return {};
    s.width = across * 16;
    s.height = units * 16 * (s.frames_only ? 1 : 2);
    if (!s.frames_only) b.bit();
    b.bit();
    s.shown = {0, 0, s.width, s.height};
    if (b.bit()) {
        const auto left = b.ue(), right = b.ue(), top = b.ue(), bottom = b.ue();
        const unsigned x = s.chroma == 1 || s.chroma == 2 ? 2 : 1, y = (s.chroma == 1 ? 2 : 1) * (s.frames_only ? 1 : 2);
        if (Va(left) + right >= s.width / x || Va(top) + bottom >= s.height / y) return {};
        s.shown = {left * x, top * y, s.width - (left + right) * x, s.height - (top + bottom) * y};
    }
    const bool in_order = s.order_type == 2 || s.profile == 66;
    s.reorder = in_order ? 0 : most_pictures(s);
    if (!b.bit()) return b.over() ? std::nullopt : std::optional(s);
    // Video usability information (annex E).
    if (b.bit()) {
        constexpr Byte ratios[17][2] = {{1, 1}, {1, 1}, {12, 11}, {10, 11}, {16, 11}, {40, 33}, {24, 11}, {20, 11}, {32, 11}, {80, 33}, {18, 11}, {15, 11},
                                        {64, 33}, {160, 99}, {4, 3}, {3, 2}, {2, 1}};
        const auto kind = b.bits(8);
        if (kind < 17) { s.aspect_x = ratios[kind][0]; s.aspect_y = ratios[kind][1]; }
        else if (kind == 255) {
            const auto x = b.bits(16), y = b.bits(16);
            if (x && y) { s.aspect_x = x; s.aspect_y = y; }
        }
    }
    if (b.bit()) b.bit();
    if (b.bit()) {
        b.bits(3);
        s.full_range = b.bit();
        if (b.bit()) {
            b.bits(16);
            const auto matrix = b.bits(8);
            s.has_matrix = matrix == 1 || matrix == 5 || matrix == 6;
            s.hd_matrix = matrix == 1;
        }
    }
    if (b.bit()) { b.ue(); b.ue(); }
    if (b.bit()) {
        const auto tick = b.bits(32), scale = b.bits(32);
        b.bit();
        if (tick && scale && tick <= INT32_MAX) { s.rate = scale; s.scale = tick * 2; }
    }
    const auto buffering = [&] {
        const auto count = b.ue() + 1;
        b.bits(8);
        for (unsigned i = 0; i < count && i < 32; ++i) { b.ue(); b.ue(); b.bit(); }
        b.bits(20);
    };
    const bool nal = b.bit();
    if (nal) buffering();
    const bool vcl = b.bit();
    if (vcl) buffering();
    if (nal || vcl) b.bit();
    b.bit();
    if (b.bit()) {
        b.bit();
        for (unsigned i = 0; i < 4; ++i) b.ue();
        const auto reorder = b.ue();
        if (!b.over() && reorder <= 16) s.reorder = reorder;
    }
    return s;
}

std::optional<Pps> Pps::parse(std::span<const Byte> unit) {
    if (unit.size() < 2 || (unit[0] & 31) != 8) return {};
    Bits b(unit.subspan(1), 32);
    Pps p;
    p.id = b.ue();
    p.sps = b.ue();
    b.bit();
    p.order_present = b.bit();
    return p.id > 255 || p.sps > 31 || b.over() ? std::nullopt : std::optional(p);
}

std::vector<std::span<const Byte>> split(std::span<const Byte> bytes) {
    std::vector<std::span<const Byte>> out;
    std::size_t start = SIZE_MAX;
    const auto add = [&](std::size_t end) {
        if (start == SIZE_MAX) return;
        while (end > start && !bytes[end - 1]) --end;
        if (end > start) out.push_back(bytes.subspan(start, end - start));
    };
    for (std::size_t i = 0; i + 2 < bytes.size();) {
        if (bytes[i + 2] > 1) { i += 3; continue; }
        if (!bytes[i] && !bytes[i + 1] && bytes[i + 2] == 1) {
            add(i);
            start = i += 3;
        } else ++i;
    }
    add(bytes.size());
    return out;
}

std::vector<Byte> avc_config(std::span<const std::vector<Byte>> sps, std::span<const std::vector<Byte>> pps) {
    if (sps.empty() || sps[0].size() < 4) return {};
    std::vector<Byte> out{1, sps[0][1], sps[0][2], sps[0][3], 0xff};
    const auto add = [&](std::span<const std::vector<Byte>> sets, Byte flags) {
        out.push_back(Byte(flags | sets.size()));
        for (const auto& s : sets) {
            out.push_back(Byte(s.size() >> 8));
            out.push_back(Byte(s.size()));
            out.insert(out.end(), s.begin(), s.end());
        }
    };
    add(sps, 0xe0);
    add(pps, 0);
    return out;
}

// ---- Pictures ----------------------------------------------------------

std::optional<Decoder::Slice> Decoder::parse_slice(std::span<const Byte> unit, std::shared_ptr<const Sps>& sps) const {
    Bits b(unit.subspan(1), 64);
    Slice s;
    s.idr = (unit[0] & 31) == 5;
    s.reference = unit[0] & 0x60;
    b.ue(); // the first macroblock
    b.ue();
    s.pps = b.ue();
    const auto p = pps_.find(s.pps);
    if (p == pps_.end()) return {};
    const auto found = sps_.find(p->second.sps);
    if (found == sps_.end()) return {};
    sps = found->second;
    if (sps->separate_planes) b.bits(2);
    s.frame_num = b.bits(sps->frame_num_bits);
    if (!sps->frames_only && (s.field = b.bit())) s.bottom = b.bit();
    if (s.idr) s.idr_id = b.ue();
    if (sps->order_type == 0) {
        s.order_lsb = b.bits(sps->order_bits);
        if (p->second.order_present && !s.field) s.delta_bottom = b.se();
    } else if (sps->order_type == 1 && !sps->delta_always_zero) {
        s.delta[0] = b.se();
        if (p->second.order_present && !s.field) s.delta[1] = b.se();
    }
    return s;
}

// Whether a slice belongs to another picture than the ones before (7.4.1.2.4).
bool Decoder::starts_picture(const Slice& s) const {
    const auto& f = unit_.first;
    return s.frame_num != f.frame_num || s.pps != f.pps || s.field != f.field || s.bottom != f.bottom || s.reference != f.reference || s.idr != f.idr ||
           s.idr_id != f.idr_id || s.order_lsb != f.order_lsb || s.delta_bottom != f.delta_bottom || s.delta[0] != f.delta[0] || s.delta[1] != f.delta[1];
}

bool Decoder::full() const {
    // The reorder window (up to 16 frames) must still make progress
    // until at least one frame can be returned. Count it toward the
    // high-water mark, including for a single multi-picture sample.
    return !ready.empty() && (ready.size() + waiting_.size() >= 16 || decoded_bytes_ >= (64u << 20));
}

void Decoder::push(std::vector<Byte> bytes, std::optional<mf::Time> time, std::optional<mf::Time> duration) {
    input_ = std::move(bytes);
    units_ = split(input_);
    time_ = time;
    duration_ = duration;
    resume();
}

void Decoder::resume() {
    while (cursor_ < units_.size()) {
        if (full()) return;
        const auto unit = units_[cursor_++];
        const auto type = unit[0] & 31;
        const auto begin = [&] {
            unit_.time = std::exchange(time_, std::nullopt);
            unit_.duration = std::exchange(duration_, std::nullopt);
        };
        if (type >= 6 && type <= 9) { // these come before the slices of their picture
            if (unit_.pictures) complete();
            if (time_ && !unit_.time) begin();
            if (type == 7) {
                if (auto s = Sps::parse(unit)) {
                    sps_bytes_[s->id].assign(unit.begin(), unit.end());
                    sps_[s->id] = std::make_shared<const Sps>(std::move(*s));
                }
            } else if (type == 8) {
                if (const auto p = Pps::parse(unit)) {
                    pps_bytes_[p->id].assign(unit.begin(), unit.end());
                    pps_[p->id] = *p;
                }
            }
            continue;
        }
        if (type != 1 && type != 5) continue; // data partitions are not in the profiles here
        std::shared_ptr<const Sps> sps;
        const auto slice = parse_slice(unit, sps);
        if (!slice) continue;
        if (unit_.pictures && starts_picture(*slice)) {
            // The second field stays with the first.
            const auto& f = unit_.first;
            if (f.field && slice->field && f.bottom != slice->bottom && f.frame_num == slice->frame_num && !unit_.both_fields && !(slice->idr && !f.idr))
                unit_.both_fields = true;
            else if (!unit_.both_fields || slice->bottom == f.bottom || slice->frame_num != f.frame_num) complete();
        }
        if (!unit_.pictures) {
            if (time_ && !unit_.time) begin();
            unit_.first = *slice;
            unit_.sps = sps;
            unit_.pictures = true;
        }
        const auto size = Dword(unit.size());
        if (unit_.data.empty()) unit_.data.reserve(4 + unit.size());
        for (const int shift : {24, 16, 8, 0}) unit_.data.push_back(Byte(size >> shift));
        unit_.data.insert(unit_.data.end(), unit.begin(), unit.end());
    }
    cursor_ = 0;
    decltype(units_)().swap(units_);
    decltype(input_)().swap(input_);
    if (std::exchange(finishing_, false)) finish();
}

void Decoder::pop() {
    decoded_bytes_ -= ready.front().picture->nv12.size();
    ready.pop_front();
    if (!units_.empty()) resume();
    else if (finishing_ && !full()) finish();
}

// The place of a picture in the order of display (8.2.1).
int Decoder::order_of(const Slice& s, const Sps& sps) {
    const int frame_num = int(s.frame_num), most = 1 << sps.frame_num_bits;
    if (sps.order_type == 0) {
        if (s.idr) previous_msb_ = previous_lsb_ = 0;
        const int span = 1 << sps.order_bits, lsb = int(s.order_lsb);
        int msb = previous_msb_;
        if (lsb < previous_lsb_ && previous_lsb_ - lsb >= span / 2) msb += span;
        else if (lsb > previous_lsb_ && lsb - previous_lsb_ > span / 2) msb -= span;
        if (s.reference) { previous_msb_ = msb; previous_lsb_ = lsb; }
        return msb + lsb + std::min(0, s.delta_bottom);
    }
    if (s.idr) frame_num_offset_ = 0;
    else if (previous_frame_num_ > s.frame_num) frame_num_offset_ += most;
    previous_frame_num_ = s.frame_num;
    const int number = frame_num_offset_ + frame_num;
    if (sps.order_type == 2) return s.idr ? 0 : 2 * number - !s.reference;
    int position = sps.offsets.empty() ? 0 : number;
    if (!s.reference && position > 0) --position;
    int expected = 0;
    if (position > 0) {
        const int cycle = int(sps.offsets.size()), round = (position - 1) / cycle;
        int sum = 0;
        for (const auto o : sps.offsets) sum += o;
        expected = round * sum;
        for (int i = 0; i <= (position - 1) % cycle; ++i) expected += sps.offsets[std::size_t(i)];
    }
    if (!s.reference) expected += sps.offset_for_non_reference;
    return expected + s.delta[0];
}

bool Decoder::prepare(const Sps& sps) {
    // Only the sets of this stream; others may have been replaced long ago.
    std::vector<std::vector<Byte>> first{sps_bytes_[sps.id]}, second;
    for (const auto& [id, p] : pps_) if (p.sps == sps.id) second.push_back(pps_bytes_[id]);
    auto config = avc_config(first, second);
    if (host_ && config == config_) return true;
    const std::map<std::string, std::vector<Byte>> atoms{{"avcC", config}};
    if (!host_ || !host_->change('avc1', sps.shown.width, sps.shown.height, atoms)) host_ = HostVideoDecoder::open('avc1', sps.shown.width, sps.shown.height, atoms);
    config_ = std::move(config);
    return host_ != nullptr;
}

void Decoder::complete() {
    auto unit = std::exchange(unit_, {});
    if (!unit.pictures) return;
    if (!started_ && !unit.first.idr) {
        // A stream may start at a recovery point; the decoder says whether it can.
        previous_frame_num_ = unit.first.frame_num;
    }
    started_ = true;
    const auto& sps = *unit.sps;
    if (unit.first.idr) release(0), last_.reset();
    const int order = order_of(unit.first, sps);
    if (!prepare(sps)) return;
    if (auto decoded = host_->decode(unit.data, 0)) last_ = std::make_shared<VideoFrame>(std::move(*decoded));
    if (!last_) return;
    const auto& picture = last_;
    Frame f;
    f.sps = unit.sps;
    f.time = unit.time;
    f.duration = unit.duration;
    f.key = unit.first.idr;
    // Put into a picture of whole macroblocks, continued at the edges.
    const auto w = sps.width, h = sps.height;
    if (picture->width == w && picture->height == h && sps.shown.width == w && sps.shown.height == h) {
        f.picture = picture;
    } else {
        auto padded = std::make_shared<VideoFrame>();
        padded->width = w;
        padded->height = h;
        padded->nv12.resize(std::size_t(w) * h * 3 / 2);
        for (Dword y = 0; y < h + h / 2; ++y) {
            const bool chroma = y >= h;
            const auto row = chroma ? y - h : y, scale = chroma ? 2u : 1u;
            const auto rows = std::min(sps.shown.height, picture->height) / scale;
            const auto from_row = std::min(rows - 1, row < sps.shown.y / scale ? 0 : row - sps.shown.y / scale);
            const auto* from = picture->nv12.data() + std::size_t(picture->width) * ((chroma ? picture->height : 0) + from_row);
            auto* to = padded->nv12.data() + std::size_t(w) * y;
            const auto columns = std::min({sps.shown.width, picture->width, w - sps.shown.x}) & ~1u;
            std::copy_n(from, columns, to + sps.shown.x);
            for (auto x = sps.shown.x; x-- > 0;) to[x] = to[x + scale];
            for (auto x = sps.shown.x + columns; x < w; ++x) to[x] = to[x - scale];
        }
        f.picture = std::move(padded);
    }
    decoded_bytes_ += f.picture->nv12.size();
    waiting_.push_back({std::move(f), order});
    release(sps.reorder);
}

void Decoder::release(std::size_t keep) {
    while (waiting_.size() > keep) {
        const auto next = std::ranges::min_element(waiting_, {}, &Waiting::order);
        ready.push_back(std::move(next->frame));
        waiting_.erase(next);
    }
}
void Decoder::finish() {
    if (!units_.empty() || (unit_.pictures && full())) {
        finishing_ = true;
        return;
    }
    finishing_ = false;
    complete();
    release(0);
}
void Decoder::reset() {
    unit_ = {};
    decltype(units_)().swap(units_);
    decltype(input_)().swap(input_);
    cursor_ = decoded_bytes_ = 0;
    finishing_ = false;
    waiting_.clear();
    ready.clear();
    host_.reset();
    last_.reset();
    started_ = false;
    previous_msb_ = previous_lsb_ = frame_num_offset_ = 0;
}

} // namespace transmute::win64::media::h264
