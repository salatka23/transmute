#pragma once

#include "win64/media/host_codec.hpp"
#include "win64/media/raster.hpp"

#include <deque>

// H.264 streams (ITU-T H.264): units taken out of the byte stream format,
// decoded by the platform and put back into the order of display.
namespace transmute::win64::media::h264 {

struct Sps {
    unsigned id{}, profile{}, constraints{}, level{}, chroma{1};
    Dword width{}, height{}; // coded, whole macroblocks
    Box shown;
    unsigned frame_num_bits{4}, order_type{}, order_bits{4}, references{};
    bool delta_always_zero{}, frames_only{true}, separate_planes{};
    int offset_for_non_reference{}, offset_top_bottom{};
    std::vector<int> offsets;
    Dword aspect_x{1}, aspect_y{1}, rate{}, scale{};
    bool full_range{}, hd_matrix{}, has_matrix{};
    unsigned reorder{}; // pictures that may have to wait for another

    static std::optional<Sps> parse(std::span<const Byte> unit);
};
struct Pps {
    unsigned id{}, sps{};
    bool order_present{};
    static std::optional<Pps> parse(std::span<const Byte> unit);
};
// The units between start codes.
std::vector<std::span<const Byte>> split(std::span<const Byte> bytes);
// The atom of MPEG-4 files that holds parameter sets.
std::vector<Byte> avc_config(std::span<const std::vector<Byte>> sps, std::span<const std::vector<Byte>> pps);

struct Frame {
    std::shared_ptr<const VideoFrame> picture; // coded size, shared with error concealment
    std::shared_ptr<const Sps> sps;
    std::optional<mf::Time> time, duration;
    bool key{};
};

class Decoder {
public:
    // Takes bytes in the byte stream format, cut anywhere between units.
    bool full() const;
    void pop();
    void push(std::vector<Byte> bytes, std::optional<mf::Time> time, std::optional<mf::Time> duration);
    void finish(); // no more units belong to the last picture, and none comes before it
    void reset();
    std::deque<Frame> ready;
private:
    struct Slice { unsigned type_and_ref{}, frame_num{}, pps{}, order_lsb{}, idr_id{}; bool idr{}, field{}, bottom{}, reference{}; int delta_bottom{}, delta[2]{}; };
    struct Unit {
        std::vector<Byte> data; // with lengths in place of start codes
        Slice first;
        bool pictures{}, both_fields{};
        std::optional<mf::Time> time, duration;
        std::shared_ptr<const Sps> sps;
    };
    struct Waiting { Frame frame; int order; };

    std::optional<Slice> parse_slice(std::span<const Byte> unit, std::shared_ptr<const Sps>& sps) const;
    bool starts_picture(const Slice& s) const;
    int order_of(const Slice& s, const Sps& sps);
    void resume();
    void complete();
    void release(std::size_t keep);
    bool prepare(const Sps& sps);

    std::map<unsigned, std::vector<Byte>> sps_bytes_, pps_bytes_;
    std::map<unsigned, std::shared_ptr<const Sps>> sps_;
    std::map<unsigned, Pps> pps_;
    Unit unit_;
    std::vector<Waiting> waiting_;
    std::unique_ptr<HostVideoDecoder> host_;
    std::vector<Byte> config_; // what the host decoder was made with
    int previous_msb_{}, previous_lsb_{}, frame_num_offset_{};
    unsigned previous_frame_num_{};
    bool started_{};
    std::shared_ptr<const VideoFrame> last_; // shown again where a picture is damaged
    // Keep an oversized input compressed and resume as the caller takes
    // pictures. Spans refer to input_, never to guest or caller storage.
    std::vector<Byte> input_;
    std::vector<std::span<const Byte>> units_;
    std::size_t cursor_{}, decoded_bytes_{};
    std::optional<mf::Time> time_, duration_;
    bool finishing_{};
};

} // namespace transmute::win64::media::h264
