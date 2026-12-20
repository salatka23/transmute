#include "win64/managed/heap.hpp"

#include <algorithm>

namespace transmute::win64::managed::detail {

Heap::Entry& Heap::get(Va id) {
    if (id > UINT32_MAX) fail("invalid managed object ID");
    const auto it = entries_.find(static_cast<Word>(id));
    if (it == entries_.end()) fail("expired managed object reference");
    return it->second;
}

void Heap::account(Entry& entry, Va bytes) {
    if (bytes > limit-kept_-stats_.live_bytes) fail("managed heap limit");
    entry.bytes += bytes;
    stats_.live_bytes += bytes;
    stats_.peak_bytes = std::max(stats_.peak_bytes,stats_.live_bytes);
}

void Heap::keep(Va bytes) {
    // Metadata-derived type state lasts for this activation, independently
    // of collectible objects. Bound both together but report them separately.
    if (bytes > limit-kept_-stats_.live_bytes) fail("managed heap limit");
    kept_ += bytes;
}

Value Heap::allocate(Item::Tag tag, Token type) {
    if (next_id_ == UINT32_MAX) fail("managed object ID limit");
    auto& entry = entries_[++next_id_];
    account(entry,sizeof(Entry));
    entry.object.tag = tag;
    entry.object.type = type;
    if (tag != Item::MethodHandle) ++stats_.allocations;
    return Value::ref(next_id_);
}

void Heap::grow(Value owner, Va bytes) {
    account(get(owner.bits),bytes);
}

Item& Heap::at(Value ref) {
    if (ref.kind != Kind::Ref) fail("invalid object reference");
    return get(ref.bits).object;
}

Value Heap::pointer(const Method& method, const Context& context, Value receiver) {
    const auto ref = allocate(Item::MethodHandle);
    grow(ref,sizeof(Function)+sizeof(Type)*(context.owner.size()+context.method.size()));
    at(ref).function = std::make_unique<Function>(Function{&method,context,receiver});
    return {ref.bits,Kind::Function};
}

const Function& Heap::function(Value address) const {
    if (address.kind != Kind::Function || address.bits > UINT32_MAX) fail("invalid method pointer");
    const auto it = entries_.find(static_cast<Word>(address.bits));
    if (it == entries_.end() || !it->second.object.function) fail("expired method pointer");
    return *it->second.object.function;
}

void Heap::trace(Value value) {
    Va id{};
    switch (value.kind) {
    case Kind::Function: case Kind::Record: case Kind::Ref:
        id = value.bits;
        break;
    case Kind::Field: case Kind::Element: case Kind::Box:
        id = value.bits >> 32;
        break;
    default:
        // Static fields and frame slots are independently rooted. Numeric
        // values are never conservatively mistaken for managed object IDs.
        return;
    }
    if (!id) return;
    auto& entry = get(id);
    if (!entry.marked) {
        entry.marked = true;
        pending_.push_back(static_cast<Word>(id));
    }
}

void Heap::collect() {
    // Traverse iteratively, so depth and cycles in an object graph cannot
    // exhaust the host stack. Do not follow a WeakReference target.
    for (auto* roots = roots_; roots; roots = roots->previous_) roots->trace_();
    while (!pending_.empty()) {
        const auto& item = get(pending_.back()).object;
        pending_.pop_back();
        trace(item.inner);
        if (item.function) trace(item.function->receiver);
        for (const auto& value : item.elements) trace(value);
        for (const auto& [id,value] : item.fields) trace(value);
    }
    // Clear dead weak links before releasing any object, regardless of
    // table order. A target reachable via a different root is left intact.
    for (auto& [id,entry] : entries_) {
        auto& weak = entry.object.weak;
        if (entry.marked && weak.bits && !get(weak.bits).marked) weak = Value::ref();
    }
    for (auto it = entries_.begin(); it != entries_.end();) {
        auto& entry = it->second;
        if (!entry.marked) {
            stats_.live_bytes -= entry.bytes;
            if (entry.object.tag != Item::MethodHandle) ++stats_.reclaimed;
            it = entries_.erase(it);
        } else {
            entry.marked = false;
            ++it;
        }
    }
    ++stats_.collections;
    next_sweep_ = stats_.live_bytes + std::max<Va>(1u << 20,stats_.live_bytes);
}

} // namespace transmute::win64::managed::detail
