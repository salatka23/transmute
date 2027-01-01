// KUSER_SHARED_DATA layout follows the public Windows SDK definition. Only
// fields that user-mode programs are documented or known to read are set.
#include "win64/runtime/shared_data.hpp"
#include "win64/runtime/time_zone.hpp"
#include "win64/x64/features.hpp"

#include <os/lock.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <span>
#include <stdexcept>
#include <thread>

namespace transmute::win64 {
namespace {

constexpr std::size_t interrupt_time = 0x008, system_time = 0x014, time_zone_bias = 0x020,
    image_number = 0x02c, system_root = 0x030, build_number = 0x260, product_type = 0x264,
    product_valid = 0x268, native_architecture = 0x26a, major_version = 0x26c,
    minor_version = 0x270, processor_features = 0x274, tick_multiplier = 0x004,
    qpc_frequency = 0x300, tick_count = 0x320, active_processors = 0x3c0;
constexpr std::uint32_t multiplier = 0x0fa00000; // 15.625 ms per tick in 8.24 fixed point

// Nothing writes this page from the guest, so readers never need to wait.
struct alignas(128) Fence final : MemoryFence {
    const Va pid = static_cast<Va>(getpid());
    os_unfair_lock gate_ = OS_UNFAIR_LOCK_INIT;
    Key key() const noexcept override { return {SharedUserData::address, pid}; }
    Va stamp() const noexcept override { return 0; }
    void lock() override { os_unfair_lock_lock(&gate_); }
    void unlock() noexcept override { os_unfair_lock_unlock(&gate_); }
};

} // namespace

struct SharedUserData::Impl final : MemoryView {
    std::size_t native_page_size = static_cast<std::size_t>(getpagesize());
    std::span<std::byte> page;
    mutable Fence gate;
    std::mutex mutex;
    std::condition_variable wake;
    bool stopping{};
    std::thread updater;
    const std::chrono::steady_clock::time_point boot = std::chrono::steady_clock::now();

    Impl() {
        void* p = mmap(nullptr, native_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) throw std::runtime_error("shared user data allocation failed");
        // Only one 4 KiB guest page is published; the rest stays unused.
        page = {static_cast<std::byte*>(p), page_size};
    }
    ~Impl() override { munmap(page.data(), native_page_size); }

    std::span<std::byte> bytes() const noexcept override { return page; }
    MemoryFence& fence() const noexcept override { return gate; }
    bool copy_on_write() const noexcept override { return false; }
    Va revision() const noexcept override { return 0; }
    void changed() noexcept override {}
    void flush(std::size_t, std::size_t) override {}

    template<class T> void put(std::size_t offset, T value) {
        std::memcpy(page.data()+offset,&value,sizeof value);
    }
    // KSYSTEM_TIME: writers store High2Time, LowPart, then High1Time. A
    // reader retries until High1Time equals High2Time.
    void time(std::size_t offset, std::uint64_t value) {
        auto* fields = reinterpret_cast<std::uint32_t*>(page.data()+offset);
        __atomic_store_n(&fields[2],static_cast<std::uint32_t>(value >> 32),__ATOMIC_RELEASE);
        __atomic_store_n(&fields[0],static_cast<std::uint32_t>(value),__ATOMIC_RELEASE);
        __atomic_store_n(&fields[1],static_cast<std::uint32_t>(value >> 32),__ATOMIC_RELEASE);
    }
    void update() {
        using namespace std::chrono;
        const auto since = duration_cast<nanoseconds>(steady_clock::now() - boot).count() / 100;
        // A machine that booted a few minutes ago; never zero or negative.
        const auto interrupt = static_cast<std::uint64_t>(since) + 3000000000ull;
        const auto now = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        time(interrupt_time,interrupt);
        time(system_time,static_cast<std::uint64_t>(now) * 10 + 116444736000000000ull);
        // GetTickCount = (TickCountQuad * TickCountMultiplier) >> 24
        time(tick_count,interrupt / 156250);
    }
    void run() {
        time(time_zone_bias,std::uint64_t(file_time_now()-local_time_now()));
        std::unique_lock lock(mutex);
        while (!wake.wait_for(lock,std::chrono::milliseconds(1),[&] { return stopping; })) update();
    }
};

SharedUserData::SharedUserData(Memory& memory) : impl_(std::make_shared<Impl>()) {
    auto& p = *impl_;
    p.put<std::uint32_t>(tick_multiplier,multiplier);
    p.put<std::uint16_t>(image_number,0x8664);
    p.put<std::uint16_t>(image_number+2,0x8664);
    constexpr char16_t root[] = u"C:\\Windows";
    std::memcpy(p.page.data()+system_root,root,sizeof root);
    p.put<std::uint32_t>(build_number,19045);
    p.put<std::uint32_t>(product_type,1); // NtProductWinNt
    p.put<std::uint8_t>(product_valid,1);
    p.put<std::uint16_t>(native_architecture,9); // PROCESSOR_ARCHITECTURE_AMD64
    p.put<std::uint32_t>(major_version,10);
    p.put<std::uint32_t>(minor_version,0);
    for (unsigned feature = 0; feature < 64; ++feature)
        p.put<std::uint8_t>(processor_features+feature,processor_feature(feature));
    p.put<std::int64_t>(qpc_frequency,10000000);
    p.put<std::uint32_t>(active_processors,8);
    p.update();
    memory.map_view(address,Read,impl_);
    p.updater = std::thread([impl = impl_.get()] { impl->run(); });
}

SharedUserData::~SharedUserData() {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->wake.notify_all();
    if (impl_->updater.joinable()) impl_->updater.join();
}

} // namespace transmute::win64
