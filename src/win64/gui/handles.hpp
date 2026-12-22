#pragma once

#include "win64/abi/call.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <list>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace transmute::win64::handles {

enum class Kind : std::uint8_t { user, gdi, other };

// No slot is left. Creation functions report it as a Win32 failure.
struct Exhausted { std::uint32_t error; };

// USER and GDI handles of one process. As on Windows, the low word names a
// slot and the high word counts how often that slot was reused, so a freed
// handle does not become a different object: its slot first waits behind
// `quarantine` other freed slots and then returns with a new high word. A
// particular value repeats only after its slot went through every
// generation, well over a hundred million creations later.
//
// The first generation keeps the historical 0x5xxxx values. Slots from
// `slots` up are never issued: that part of the low word belongs to fixed
// handles (window stations, stock objects, desktop, monitor). Later
// generations stay away from the ranges other subsystems use.
class Table {
public:
    static constexpr Va slots = 0xfd00;
    static constexpr std::uint16_t first_generation = 5, second_generation = 0x100, last_generation = 0x4fff;

    explicit Table(Va capacity = slots, std::size_t quarantine = 4096)
        : limit_(capacity), quarantine_(quarantine) {}

    Va issue(Kind kind) {
        std::lock_guard lock(mutex_);
        Va slot;
        if (free_.size() > quarantine_ || (next_ >= limit_ && !free_.empty())) {
            slot = free_.front();
            free_.pop_front();
        } else if (next_ < limit_) {
            slot = next_++;
            if (slots_.size() <= slot) slots_.resize(slot + 1);
        } else throw Exhausted{kind == Kind::user ? 1158u : 8u}; // ERROR_NO_MORE_USER_HANDLES
        auto& entry = slots_[slot];
        entry.used = true;
        entry.kind = kind;
        ++live_[std::size_t(kind)];
        return Va(entry.generation) << 16 | slot;
    }

    // Values this table did not issue (stock objects) are ignored.
    void release(Va handle) {
        std::lock_guard lock(mutex_);
        const auto slot = handle & 0xffff;
        if (slot >= slots_.size()) return;
        auto& entry = slots_[slot];
        if (!entry.used || handle >> 16 != entry.generation) return;
        entry.used = false;
        entry.generation = entry.generation == first_generation ? second_generation :
                           entry.generation == last_generation ? first_generation : entry.generation + 1;
        --live_[std::size_t(entry.kind)];
        free_.push_back(std::uint16_t(slot));
    }

    std::size_t live(Kind kind) const {
        std::lock_guard lock(mutex_);
        return live_[std::size_t(kind)];
    }

private:
    struct Slot { std::uint16_t generation{first_generation}; bool used{}; Kind kind{}; };
    mutable std::mutex mutex_;
    const Va limit_;
    const std::size_t quarantine_;
    Va next_{1};
    std::vector<Slot> slots_;
    std::deque<std::uint16_t> free_;
    std::array<std::size_t, 3> live_{};
};

// Objects by handle. Erasing an object returns its handle to the table, so
// no destruction path can forget to. The base is private because
// std::erase_if would otherwise bypass that.
template <class T>
class Map : std::map<Va, T> {
    using Base = std::map<Va, T>;
    Table* table_;
public:
    using typename Base::iterator;
    using typename Base::const_iterator;
    using typename Base::value_type;
    using Base::begin, Base::end, Base::rbegin, Base::rend, Base::find, Base::contains, Base::at,
          Base::size, Base::empty, Base::emplace, Base::try_emplace, Base::operator[];

    explicit Map(Table& table) : table_(&table) {}
    Map(const Map&) = delete;
    Map& operator=(const Map&) = delete;

    iterator erase(const_iterator at) {
        const auto id = at->first;
        auto next = Base::erase(at);
        table_->release(id);
        return next;
    }
    iterator erase(iterator at) { return erase(const_iterator(at)); }
    std::size_t erase(Va id) {
        auto at = Base::find(id);
        if (at == Base::end()) return 0;
        erase(const_iterator(at));
        return 1;
    }
    template <class Predicate>
    friend std::size_t erase_if(Map& map, Predicate predicate) {
        std::size_t count = 0;
        for (auto it = map.begin(); it != map.end();)
            if (predicate(*it)) { it = map.erase(it); ++count; } else ++it;
        return count;
    }
};

// The same, visited in the order the objects were created. Handle values
// do not say which object is older once slots are reused.
template <class T>
class Sequence {
public:
    using value_type = std::pair<const Va, T>;
    using iterator = typename std::list<value_type>::iterator;
    using const_iterator = typename std::list<value_type>::const_iterator;

    explicit Sequence(Table& table) : table_(&table) {}
    Sequence(const Sequence&) = delete;
    Sequence& operator=(const Sequence&) = delete;

    iterator begin() { return items_.begin(); }
    iterator end() { return items_.end(); }
    const_iterator begin() const { return items_.begin(); }
    const_iterator end() const { return items_.end(); }
    auto rbegin() { return items_.rbegin(); }
    auto rend() { return items_.rend(); }
    std::size_t size() const { return items_.size(); }
    bool empty() const { return items_.empty(); }
    bool contains(Va id) const { return index_.contains(id); }
    iterator find(Va id) {
        auto at = index_.find(id);
        return at == index_.end() ? items_.end() : at->second;
    }
    void emplace(Va id, T value) {
        items_.emplace_back(id, std::move(value));
        index_.emplace(id, std::prev(items_.end()));
    }
    std::size_t erase(Va id) {
        auto at = index_.find(id);
        if (at == index_.end()) return 0;
        items_.erase(at->second);
        index_.erase(at);
        table_->release(id);
        return 1;
    }

private:
    Table* table_;
    std::list<value_type> items_;
    std::unordered_map<Va, iterator> index_;
};

// A handle that is in use without an object behind it yet. It returns to
// the table unless take() hands it to a map.
class Pending {
public:
    Pending(Table& table, Kind kind) : table_(table), id_(table.issue(kind)) {}
    ~Pending() { if (id_) table_.release(id_); }
    Pending(const Pending&) = delete;
    Pending& operator=(const Pending&) = delete;
    Va get() const { return id_; }
    Va take() { return std::exchange(id_, 0); }
private:
    Table& table_;
    Va id_;
};

} // namespace transmute::win64::handles
