#pragma once

#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

namespace transmute::win64 {

// Descriptors on their way to another process. They close with the list.
class Descriptors {
public:
    Descriptors() = default;
    ~Descriptors() { for (const int fd : list_) if (fd >= 0) ::close(fd); }
    Descriptors(Descriptors&& other) noexcept : list_(std::exchange(other.list_,{})) {}
    Descriptors& operator=(Descriptors&& other) noexcept { std::swap(list_,other.list_); return *this; }
    void add(int fd) { list_.push_back(fd); }
    std::size_t size() const { return list_.size(); }
    int operator[](std::size_t index) const { return list_[index]; }
    // The caller owns the result; -1 when there is none.
    int take(std::size_t index) { return index < list_.size() ? std::exchange(list_[index],-1) : -1; }
    std::span<const int> all() const { return list_; }
private:
    std::vector<int> list_;
};

// A handle as another process can receive it: what it refers to, its rights
// and its flags. `kind` names the table that wrote `data`.
struct Transfer {
    enum class Kind : std::uint8_t { none, sync, thread, process, job, pipe, console, stream, file, section, named_pipe,
                                     port, key, token, socket };
    Kind kind{};
    std::uint32_t access{}, flags{};
    std::vector<std::uint8_t> data;
    Descriptors fds;
    // The arena's object behind the handle, by index and generation. The
    // sender lends it, so that it outlives the sender's own handle.
    std::optional<std::pair<std::uint32_t,std::uint32_t>> shared;

    template<class T> requires(std::is_trivially_copyable_v<T> && !std::is_convertible_v<const T&,std::u16string_view>)
    void put(const T& value) {
        const auto* from = reinterpret_cast<const std::uint8_t*>(&value);
        data.insert(data.end(),from,from+sizeof value);
    }
    void put(std::u16string_view text) {
        put(static_cast<std::uint32_t>(text.size()));
        const auto* from = reinterpret_cast<const std::uint8_t*>(text.data());
        data.insert(data.end(),from,from+2*text.size());
    }
    // Reads what put() wrote, in order. Short data gives zeros.
    class Reader {
    public:
        explicit Reader(const Transfer& from) : data_(from.data) {}
        template<class T> requires std::is_trivially_copyable_v<T> T next() {
            T value{};
            if (data_.size() < sizeof value) { data_ = {}; return value; }
            std::memcpy(&value,data_.data(),sizeof value);
            data_ = data_.subspan(sizeof value);
            return value;
        }
        std::u16string text() {
            const auto units = std::min<std::size_t>(next<std::uint32_t>(),data_.size()/2);
            std::u16string result(units,0);
            std::memcpy(result.data(),data_.data(),2*units);
            data_ = data_.subspan(2*units);
            return result;
        }
    private:
        std::span<const std::uint8_t> data_;
    };
};

} // namespace transmute::win64
