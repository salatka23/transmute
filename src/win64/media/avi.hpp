#pragma once

#include "win64/media/core.hpp"

// Reads and writes the AVI and WAVE containers, from the RIFF and OpenDML
// descriptions. The container code sees a file as functions.
namespace transmute::win64::media::avi {

using ReadAt = std::function<std::size_t(std::uint64_t, std::span<Byte>)>;
using WriteAt = std::function<bool(std::uint64_t, std::span<const Byte>)>;

struct MainHeader { // 'avih'
    Dword frame_time{}, max_rate{}, padding{}, flags{}, frames{}, initial_frames{}, streams{}, buffer_size{}, width{}, height{};
    std::array<Dword, 4> reserved{};
};
struct StreamHeader { // 'strh'
    Dword type{}, handler{}, flags{};
    Word priority{}, language{};
    Dword initial_frames{}, scale{}, rate{}, start{}, length{}, buffer_size{}, quality{}, sample_size{};
    std::array<std::int16_t, 4> frame{};
};
static_assert(sizeof(MainHeader) == 56 && sizeof(StreamHeader) == 56);

constexpr Dword type_video = fourcc('v', 'i', 'd', 's'), type_audio = fourcc('a', 'u', 'd', 's');

struct Chunk {
    std::uint64_t offset{}; // of the data
    Dword size{};
    bool key{};
};

struct Stream {
    StreamHeader header;
    std::vector<Byte> format, extra; // 'strf', 'strd'
    std::string name;
    std::vector<Chunk> chunks;
    std::vector<std::uint64_t> starts; // the first sample of each chunk, for streams of fixed size samples

    // Samples of the whole stream, as far as its chunks tell.
    std::uint64_t samples() const;
    void add(const Chunk& c);
    // The chunk with a sample.
    std::size_t chunk_of(std::uint64_t sample) const;
};

struct File {
    MainHeader header;
    std::vector<Stream> streams;
    std::map<Dword, std::vector<Byte>> data; // other chunks of the header list

    // False if this is not an AVI file.
    bool read(const ReadAt& in, std::uint64_t size);
};

// A WAVE file: one stream with one chunk.
bool read_wave(const ReadAt& in, std::uint64_t size, Stream& out);

class Writer {
    std::uint64_t at_{};
    struct Entry { Dword id, flags, offset, size; };
    std::vector<Entry> index_;
    static constexpr std::uint64_t movie = 4096; // where the 'movi' list starts
public:
    // Appends the data of a stream. False when the file is full or fails.
    bool add(const WriteAt& out, unsigned stream, Stream& s, std::span<const Byte> data, bool key, Dword id = 0);
    // Writes the headers and the index.
    bool finish(const WriteAt& out, File& file);
};
bool write_wave(const WriteAt& out, const Stream& s, std::uint64_t data_bytes);
constexpr std::uint64_t wave_data(const Stream& s) { return 28 + (s.format.size() + 1) / 2 * 2; }

} // namespace transmute::win64::media::avi
