#include "alchemy/darwin/windowserver/presented_pixels.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

namespace alchemy::gui::presented {
namespace {

struct Entry {
    Pixels copied;
    std::shared_ptr<Backing> backing;
};

std::mutex& mutex() {
    static std::mutex value;
    return value;
}
std::map<WindowId, Entry>& store() {
    static std::map<WindowId, Entry> value;
    return value;
}
WindowId& latest_window() {
    static WindowId value{};
    return value;
}

std::optional<Pixels> read_entry(const Entry& entry) {
    if (entry.backing) {
        std::lock_guard backing_lock(entry.backing->mutex);
        if (entry.backing->width == 0 || entry.backing->height == 0 || entry.backing->bgra.empty()) return std::nullopt;
        return Pixels{entry.backing->width, entry.backing->height, entry.backing->bgra};
    }
    if (entry.copied.width == 0 || entry.copied.height == 0 || entry.copied.bgra.empty()) return std::nullopt;
    return entry.copied;
}

} // namespace

void note_backing(WindowId window, std::shared_ptr<Backing> backing) {
    if (!window || !backing) return;
    std::lock_guard lock(mutex());
    latest_window() = window;
    auto& entry = store()[window];
    entry.backing = std::move(backing);
    entry.copied = {};
}

void record(const WindowServer& server, WindowId window, const WindowServer::BitmapView& pixels, std::optional<Rect> content_rect) {
    if (!window || !pixels.bgra || !pixels.width || !pixels.height || pixels.stride < static_cast<std::size_t>(pixels.width) * 4) return;
    // The part of the bitmap that was shown, in its pixels (rows top first).
    long x0 = 0, y0 = 0, x1 = pixels.width, y1 = pixels.height;
    if (content_rect) {
        const auto content = server.content_rect(window).size;
        if (!(content.width > 0) || !(content.height > 0)) return;
        const double sx = pixels.width / content.width, sy = pixels.height / content.height;
        x0 = std::max(0L, static_cast<long>(std::floor(content_rect->origin.x * sx)));
        x1 = std::min<long>(pixels.width, static_cast<long>(std::ceil((content_rect->origin.x + content_rect->size.width) * sx)));
        y0 = std::max(0L, static_cast<long>(std::floor((content.height - content_rect->origin.y - content_rect->size.height) * sy)));
        y1 = std::min<long>(pixels.height, static_cast<long>(std::ceil((content.height - content_rect->origin.y) * sy)));
        if (x1 <= x0 || y1 <= y0) return;
    }
    std::lock_guard lock(mutex());
    latest_window() = window;
    auto& entry = store()[window];
    if (entry.backing) {
        // Materialize prior shared backing before applying a partial software update.
        std::lock_guard backing_lock(entry.backing->mutex);
        entry.copied.width = entry.backing->width;
        entry.copied.height = entry.backing->height;
        entry.copied.bgra = entry.backing->bgra;
        entry.backing.reset();
    }
    auto& kept = entry.copied;
    if (kept.width != pixels.width || kept.height != pixels.height) {
        kept.width = pixels.width;
        kept.height = pixels.height;
        kept.bgra.assign(static_cast<std::size_t>(pixels.width) * pixels.height * 4, 0);
    }
    const auto row_bytes = static_cast<std::size_t>(x1 - x0) * 4;
    for (long y = y0; y < y1; ++y)
        std::memcpy(kept.bgra.data() + (static_cast<std::size_t>(y) * pixels.width + x0) * 4,
                    pixels.bgra + static_cast<std::size_t>(y) * pixels.stride + static_cast<std::size_t>(x0) * 4, row_bytes);
}

std::optional<Pixels> snapshot(WindowId window) {
    std::shared_ptr<Backing> backing;
    {
        std::lock_guard lock(mutex());
        const auto found = store().find(window);
        if (found == store().end()) return std::nullopt;
        if (!found->second.backing) return read_entry(found->second);
        backing = found->second.backing;
    }
    std::lock_guard backing_lock(backing->mutex);
    if (backing->width == 0 || backing->height == 0 || backing->bgra.empty()) return std::nullopt;
    return Pixels{backing->width, backing->height, backing->bgra};
}

std::optional<Pixels> latest_snapshot() {
    std::shared_ptr<Backing> backing;
    {
        std::lock_guard lock(mutex());
        auto found = store().end();
        if (const auto id = latest_window()) found = store().find(id);
        if (found == store().end()) {
            if (store().empty()) return std::nullopt;
            found = store().begin();
        }
        if (!found->second.backing) return read_entry(found->second);
        backing = found->second.backing;
    }
    std::lock_guard backing_lock(backing->mutex);
    if (backing->width == 0 || backing->height == 0 || backing->bgra.empty()) return std::nullopt;
    return Pixels{backing->width, backing->height, backing->bgra};
}

void forget(WindowId window) {
    std::lock_guard lock(mutex());
    store().erase(window);
    if (latest_window() == window) latest_window() = 0;
}

} // namespace alchemy::gui::presented
