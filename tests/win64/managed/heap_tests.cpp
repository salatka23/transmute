#include "win64/managed/heap.hpp"

#include <chrono>
#include <cstdio>

using namespace transmute::win64::managed;
using namespace transmute::win64::managed::detail;

namespace {

void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

template<class F>
void rejects(F action, std::string_view expected) {
    try { action(); } catch (const Error& e) {
        if (std::string_view(e.what()).find(expected) != std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error("accepted a stale or oversized heap operation");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    Result stats{};
    Heap heap(stats);
    Method method{};
    const auto left = heap.allocate(Item::Instance);
    const auto right = heap.allocate(Item::Instance);
    heap.at(left).fields[1] = right;
    heap.at(right).fields[1] = left;
    const auto weak = heap.allocate(Item::Weak);
    heap.at(weak).weak = left;
    const auto receiver = heap.allocate(Item::Instance);
    const auto target = heap.pointer(method,{},receiver);
    const auto delegate = heap.allocate(Item::Delegate);
    heap.at(delegate).elements.push_back(target);
    const auto root = heap.allocate(Item::Sequence);
    heap.at(root).elements = {weak,delegate};
    Heap::Roots permanent(heap,[&] { heap.trace(Value::address(Kind::Element,root.bits,1)); });
    {
        Heap::Roots byref(heap,[&] { heap.trace(Value::address(Kind::Field,right.bits,1)); });
        heap.collect();
        check(stats.collections == 1 && stats.allocations == 6 && !stats.reclaimed,"collected live graph");
        check(heap.at(weak).weak == left && heap.function(target).receiver == receiver,"lost closure or weak link");
    }
    heap.at(root).elements.pop_back();
    heap.collect();
    check(stats.reclaimed == 4 && !heap.at(weak).weak.bits,"unreachable cycle or strong weak link");
    rejects([&] { heap.at(right); },"expired managed object");
    rejects([&] { heap.function(target); },"expired method pointer");

    // Explicitly retained edges must survive repeated pressure collections.
    // Allocate over a hard limit of cumulative data while keeping only two
    // long-lived objects. No wall-clock threshold is required for correctness.
    constexpr unsigned count = 20000, payload = 4096;
    const auto baseline = stats.live_bytes;
    for (unsigned i = 0; i < count; ++i) {
        if (heap.due()) heap.collect();
        const auto array = heap.allocate(Item::Sequence);
        heap.grow(array,payload);
        heap.at(array).elements.resize(payload/sizeof(Value),Value::i4(i));
        check(array.bits > root.bits,"reused a stale object ID");
    }
    heap.collect();
    check(stats.collections > 3 && stats.live_bytes == baseline && stats.peak_bytes < (2u<<20),
          "pressure collection did not bound live storage");
    check(stats.reclaimed == count+4 && stats.allocations == count+6,"unexpected reclamation count");
    rejects([&] { heap.grow(root,Heap::limit); },"heap limit");
    check(stats.live_bytes == baseline,"failed allocation changed byte accounting");
    std::printf("managed heap objects=%llu reclaimed=%llu collections=%llu live=%llu peak=%llu %.3f ms\n",
                stats.allocations,stats.reclaimed,stats.collections,stats.live_bytes,stats.peak_bytes,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"managed heap: %s\n",e.what());
    return 1;
}
