#include "win64/runtime/jobs.hpp"

#include "win64/runtime/files.hpp"
#include "win64/runtime/object_names.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;

using darwin::Shared;

// JOBOBJECTINFOCLASS values.
constexpr Dword basic_accounting = 1, basic_limits = 2, process_ids = 3, ui_restrictions = 4,
                end_of_job_time = 6, completion_port = 7, basic_and_io = 8, extended_limits = 9,
                cpu_rate = 15, completion_filter = 16;

// Limit flags that are valid in JOBOBJECT_BASIC_LIMIT_INFORMATION, and the
// further ones that need JOBOBJECT_EXTENDED_LIMIT_INFORMATION.
constexpr Dword basic_flags = 0xff, extended_flags = 0x7fff;

void check(Memory& memory, Va address, Va length, bool write) {
    if (!length) return;
    if (!address) throw FileError(998, "null job information buffer");
    if (write) memory.check_write(address, length);
    else for (Va p = address; p < address + length; p += page_size - (p & (page_size - 1))) memory.read<std::uint8_t>(p);
}

} // namespace

void Job::assign(Shared::Ref process) {
    share_->arena().assign(share_->index(),process);
    jobs_.deliver();
}

bool Job::contains(Shared::Ref process) const {
    auto& arena = share_->arena();
    Shared::Hold hold(arena);
    // A process that has exited still belongs to its job (IsProcessInJob).
    return arena.contains(process) && Shared::test(share_->object().job.members,process.index);
}

bool Job::terminate(Dword code) {
    auto& arena = share_->arena();
    Shared::Hold hold(arena);
    return arena.terminate_job(hold,share_->object(),code,true);
}

WaitSource Job::wait_source() {
    auto& arena = share_->arena();
    {
        // The arena's bell wakes every wait of this process.
        Shared::Hold hold(arena);
        Shared::mark(share_->object().waiters,arena.self());
    }
    return {[share = share_] {
        Shared::Hold hold(share->arena());
        return share->object().job.signaled != 0;
    }};
}

Va Job::query(Memory& m, Dword kind, Va data, Dword size, Va returned) {
    auto& arena = share_->arena();
    const auto job = [&] {
        Shared::Hold hold(arena);
        return share_->object().job;
    }();
    if (kind == process_ids) {
        if (size < 16) throw FileError(24, "job process list header");
        const auto members = arena.members(share_->index());
        const auto count = Dword(members.size());
        const Dword fits = std::min<Dword>(count, (size - 8) / 8);
        std::vector<std::byte> out(8 + 8 * fits);
        std::memcpy(out.data(), &fits, sizeof(fits));
        std::memcpy(out.data() + 4, &fits, sizeof(fits));
        for (Dword i = 0; i < fits; ++i) {
            const Va pid{members[i]};
            std::memcpy(out.data() + 8 + 8 * i, &pid, sizeof(pid));
        }
        check(m, data, out.size(), true);
        m.write(data, out.data(), out.size());
        if (returned) m.write(returned, Dword(out.size()));
        if (fits < count) throw FileError(234, "job process list truncated"); // ERROR_MORE_DATA
        return 1;
    }
    std::array<std::byte, 144> out{};
    std::size_t out_size = 0;
    auto put = [&](std::size_t offset, auto value) {
        if (out_size < offset + sizeof(value)) out_size = offset + sizeof(value);
        std::memcpy(out.data() + offset, &value, sizeof(value));
    };
    switch (kind) {
    case basic_accounting:
    case basic_and_io:
        // Times and page faults are not sampled from the host. Terminated
        // processes count only limit violations, which are not enforced.
        out_size = kind == basic_accounting ? 48 : 96;
        put(36, job.total);
        put(40, Dword(arena.members(share_->index()).size()));
        break;
    case basic_limits:
    case extended_limits:
        out_size = kind == basic_limits ? 64 : 144;
        std::memcpy(out.data(), job.limits.data(), out_size);
        break;
    case ui_restrictions: put(0, job.ui); break;
    case end_of_job_time: put(0, job.end_action); break;
    case cpu_rate:
        out_size = job.cpu_rate.size();
        std::memcpy(out.data(), job.cpu_rate.data(), out_size);
        break;
    case completion_filter: put(0, job.filter); break;
    default: throw FileError(87, "unsupported job information class");
    }
    if (size < out_size) throw FileError(24, "job information length");
    check(m, data, out_size, true);
    if (returned) m.check_write(returned, 4);
    m.write(data, out.data(), out_size);
    if (returned) m.write(returned, Dword(out_size));
    return 1;
}

Va Job::set(Memory& m, Dword kind, Va data, Dword size) {
    std::array<std::byte, 144> buf{};
    auto read = [&](std::size_t length) {
        if (size != length) throw FileError(24, "job information length");
        check(m, data, length, false);
        m.read(data, buf.data(), length);
    };
    auto dword = [&](std::size_t offset) {
        Dword value{};
        std::memcpy(&value, buf.data() + offset, sizeof(value));
        return value;
    };
    auto& arena = share_->arena();
    auto& job = share_->object().job;
    switch (kind) {
    case basic_limits:
    case extended_limits: {
        const bool extended = kind == extended_limits;
        read(extended ? 144 : 64);
        const auto flags = dword(16);
        // Accepted and reported back. Only the process count, breakaway,
        // kill-on-close and die-on-unhandled-exception limits act here
        // (a child runner always exits on an unhandled exception).
        if (flags & ~(extended ? extended_flags : basic_flags)) throw FileError(87, "invalid job limit flags");
        arena.limit_job(share_->index(), buf);
        return 1;
    }
    case ui_restrictions: {
        read(4);
        const auto value = dword(0);
        if (value & ~0x1ffu) throw FileError(87, "invalid UI restrictions");
        const Shared::Hold hold(arena);
        job.ui = value;
        return 1;
    }
    case end_of_job_time: {
        read(4);
        const auto value = dword(0);
        if (value > 1) throw FileError(87, "invalid end-of-job action");
        const Shared::Hold hold(arena);
        job.end_action = value;
        return 1;
    }
    case cpu_rate: {
        read(8);
        const Shared::Hold hold(arena);
        std::memcpy(job.cpu_rate.data(), buf.data(), 8);
        return 1;
    }
    case completion_filter: {
        read(4);
        const auto value = dword(0);
        if (value & ~0x7feu) throw FileError(87, "invalid completion filter");
        const Shared::Hold hold(arena);
        job.filter = value;
        return 1;
    }
    case completion_port: {
        read(16);
        Va key{}, port{};
        std::memcpy(&key, buf.data(), 8);
        std::memcpy(&port, buf.data() + 8, 8);
        // A null port is accepted and changes nothing. Once associated,
        // the association cannot be changed.
        if (!port) return 1;
        jobs_.associate(share_->index(),share_->generation(),port,key);
        return 1;
    }
    default:
        throw FileError(87, "unsupported job information class");
    }
}

void Jobs::bind_shared(std::shared_ptr<Shared> arena) {
    arena_ = std::move(arena);
    arena_->on_bell([this] { deliver(); });
}

std::shared_ptr<Job> Jobs::create(std::u16string_view path) {
    if (!arena_) throw FileError(1450, "no shared state for jobs"); // ERROR_NO_SYSTEM_RESOURCES
    auto made = arena_->create(path,static_cast<std::uint8_t>(ObjectType::Job),{});
    if (!made.share) throw FileError(1450, "too many kernel objects");
    if (made.existed && made.type != static_cast<std::uint8_t>(ObjectType::Job)) throw FileError(6, "not a job");
    return wrap(made);
}

std::shared_ptr<Job> Jobs::wrap(const Shared::Made& made) {
    std::lock_guard lock(mutex_);
    std::erase_if(jobs_,[](const auto& item) { return item.second.expired(); });
    auto& known = jobs_[{made.share->index(),made.share->generation()}];
    auto job = known.lock();
    if (!job) known = job = std::make_shared<Job>(made.share,*this);
    return job;
}

std::shared_ptr<Job> Jobs::adopt(unsigned index, Dword generation) {
    if (!arena_) return nullptr;
    const auto made = arena_->adopt(index,generation);
    return made.share && made.type == static_cast<std::uint8_t>(ObjectType::Job) ? wrap(made) : nullptr;
}

std::shared_ptr<Job> Jobs::own() {
    if (!arena_) return nullptr;
    Key innermost{};
    std::size_t fewest = SIZE_MAX;
    {
        Shared::Hold hold(*arena_);
        arena_->each_job(hold,arena_->self(),[&](unsigned index, Shared::Object& item) {
            // A nested job has some of the members of the job around it.
            std::size_t members = 0;
            for (const auto word : item.job.members) members += static_cast<std::size_t>(std::popcount(word));
            if (members > fewest) return;
            fewest = members;
            innermost = {index,item.generation};
        });
    }
    return fewest == SIZE_MAX ? nullptr : adopt(innermost.first,innermost.second);
}

bool Jobs::in_job(Shared::Ref process) {
    if (!arena_) return false;
    Shared::Hold hold(*arena_);
    bool found = false;
    if (arena_->contains(process)) arena_->each_job(hold,process.index,[&](unsigned, Shared::Object&) { found = true; });
    return found;
}

void Jobs::started(Dword child) {
    std::lock_guard lock(mutex_);
    running_.insert(child);
}

void Jobs::finished(Dword child) {
    {
        std::lock_guard lock(mutex_);
        running_.erase(child);
    }
    deliver();
}

void Jobs::associate(unsigned index, Dword generation, Va port, Va key) {
    if (!ports_ || !CompletionPorts::owns(port)) throw FileError(6, "not a completion port");
    {
        std::lock_guard lock(mutex_);
        if (bindings_.contains({index,generation})) throw FileError(87, "job already has a completion port");
        bindings_[{index,generation}] = ports_->associate(port,key);
    }
    // Processes that are already in the job are announced to the port.
    if (!arena_->announce_job(index)) {
        std::lock_guard lock(mutex_);
        bindings_.erase({index,generation});
        throw FileError(87, "job already has a completion port");
    }
    deliver();
}

void Jobs::deliver() {
    std::lock_guard order(delivery_);
    std::vector<std::pair<Key, CompletionPorts::Binding>> bindings;
    {
        std::lock_guard lock(mutex_);
        if (bindings_.empty()) return;
        bindings.reserve(bindings_.size());
        for (const auto& item : bindings_) bindings.push_back(item);
    }
    for (const auto& [key,binding] : bindings) {
        for (;;) {
            const auto next = arena_->next_message(key.first,key.second,[this](Dword process) {
                std::lock_guard lock(mutex_);
                return !running_.contains(process);
            });
            if (!next) break;
            if (!next->message) { // the job is gone
                std::lock_guard lock(mutex_);
                bindings_.erase(key);
                break;
            }
            ports_->complete(binding,next->process,next->message);
        }
    }
}

} // namespace transmute::win64
