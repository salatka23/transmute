#include "win64/runtime/jobs.hpp"

#include "win64/host/darwin/process.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <cstring>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;

// JOB_OBJECT_MSG_* codes (winnt.h names, values from the public documentation).
constexpr Dword msg_active_process_limit = 3, msg_active_process_zero = 4, msg_new_process = 6,
                msg_exit_process = 7, msg_abnormal_exit_process = 8;

// JOBOBJECTINFOCLASS values.
constexpr Dword basic_accounting = 1, basic_limits = 2, process_ids = 3, ui_restrictions = 4,
                end_of_job_time = 6, completion_port = 7, basic_and_io = 8, extended_limits = 9,
                cpu_rate = 15, completion_filter = 16;

// Limit flags that are valid in JOBOBJECT_BASIC_LIMIT_INFORMATION, and the
// further ones that need JOBOBJECT_EXTENDED_LIMIT_INFORMATION.
constexpr Dword basic_flags = 0xff, extended_flags = 0x7fff;
constexpr Dword active_process_flag = 0x8;

// The exit codes JOBOBJECT_ASSOCIATE_COMPLETION_PORT lists as abnormal.
bool abnormal(Dword code) {
    switch (code) {
    case 0x80000001u: case 0x80000002u: case 0x80000003u: case 0x80000004u:
    case 0xc0000005u: case 0xc0000006u: case 0xc0000008u: case 0xc0000017u:
    case 0xc000001du: case 0xc0000025u: case 0xc0000026u: case 0xc000008cu:
    case 0xc000008du: case 0xc000008eu: case 0xc000008fu: case 0xc0000090u:
    case 0xc0000091u: case 0xc0000092u: case 0xc0000093u: case 0xc0000094u:
    case 0xc0000095u: case 0xc0000096u: case 0xc00000fdu: case 0xc000013au:
        return true;
    default:
        return false;
    }
}

void check(Memory& memory, Va address, Va length, bool write) {
    if (!length) return;
    if (!address) throw FileError(998, "null job information buffer");
    if (write) memory.check_write(address, length);
    else for (Va p = address; p < address + length; p += page_size - (p & (page_size - 1))) memory.read<std::uint8_t>(p);
}

} // namespace

void Job::post(Dword message, Va process) {
    // Callers hold mutex_. Filtered messages (JobObjectCompletionFilter) and
    // jobs without a port are dropped, as Windows does.
    if (!port_ || !ports_ || (completion_filter_ & (1u << message))) return;
    ports_->complete(*port_, process, message);
}

void Job::assign(const ChildPtr& child, Dword id) {
    std::unique_lock lock(mutex_);
    if (std::ranges::any_of(members_, [&](const Member& m) { return m.id == id && m.active; }))
        throw FileError(5, "process already in job");
    Dword flags{};
    std::memcpy(&flags, limits_.data() + 16, sizeof(flags));
    Dword limit{};
    std::memcpy(&limit, limits_.data() + 48, sizeof(limit));
    if ((flags & active_process_flag) && active_ >= limit) {
        post(msg_active_process_limit, 0);
        throw FileError(1816, "job active process limit"); // ERROR_NOT_ENOUGH_QUOTA
    }
    members_.push_back({child, id, true});
    ++total_;
    ++active_;
    post(msg_new_process, id);
    lock.unlock();
    if (child) {
        child->on_exit([weak = weak_from_this(), id](Dword code) {
            if (auto job = weak.lock()) job->exited(id, code);
        });
    }
}

void Job::exited(Dword id, Dword code) {
    std::lock_guard lock(mutex_);
    const auto it = std::ranges::find_if(members_, [&](const Member& m) { return m.id == id && m.active; });
    if (it == members_.end()) return;
    it->active = false;
    it->child.reset();
    post(abnormal(code) ? msg_abnormal_exit_process : msg_exit_process, id);
    if (!--active_) post(msg_active_process_zero, 0);
}

bool Job::contains(Dword id) const {
    std::lock_guard lock(mutex_);
    // A process that has exited still belongs to its job (IsProcessInJob).
    return std::ranges::any_of(members_, [&](const Member& m) { return m.id == id; });
}

Dword Job::limit_flags() const {
    std::lock_guard lock(mutex_);
    Dword flags{};
    std::memcpy(&flags, limits_.data() + 16, sizeof(flags));
    return flags;
}

void Job::terminate(Dword code) {
    std::vector<ChildPtr> targets;
    std::function<void()> wake;
    {
        std::lock_guard lock(mutex_);
        for (const auto& m : members_)
            if (m.active && m.child) targets.push_back(m.child);
        signaled_ = true;
        wake = wake_;
    }
    for (const auto& child : targets) child->terminate(code);
    if (wake) wake();
}

void Job::handles_closed() {
    if (limit_flags() & kill_on_close) terminate(0xc0000001);
}

WaitSource Job::wait_source(std::function<void()> wake) {
    std::lock_guard lock(mutex_);
    wake_ = std::move(wake);
    return {[job = shared_from_this()] {
        std::lock_guard lock(job->mutex_);
        return job->signaled_;
    }};
}

Va Job::query(Memory& m, Dword kind, Va data, Dword size, Va returned) {
    std::lock_guard lock(mutex_);
    std::vector<std::byte> out;
    auto put = [&](std::size_t offset, auto value) {
        if (out.size() < offset + sizeof(value)) out.resize(offset + sizeof(value));
        std::memcpy(out.data() + offset, &value, sizeof(value));
    };
    switch (kind) {
    case basic_accounting:
    case basic_and_io:
        // Times and page faults are not sampled from the host. Terminated
        // processes count only limit violations, which are not enforced.
        out.resize(kind == basic_accounting ? 48 : 96);
        put(36, total_);
        put(40, active_);
        break;
    case basic_limits:
    case extended_limits:
        out.assign(limits_.begin(), limits_.begin() + (kind == basic_limits ? 64 : 144));
        break;
    case process_ids: {
        if (size < 8) throw FileError(24, "job process list header");
        Dword count{};
        for (const auto& member : members_) count += member.active;
        const Dword fits = std::min<Dword>(count, (size - 8) / 8);
        out.resize(8 + 8 * fits);
        put(0, fits);
        put(4, fits);
        Dword index{};
        for (const auto& member : members_)
            if (member.active && index < fits) put(8 + 8 * index++, Va{member.id});
        check(m, data, out.size(), true);
        m.write(data, out.data(), out.size());
        if (returned) m.write(returned, Dword(out.size()));
        if (fits < count) throw FileError(234, "job process list truncated"); // ERROR_MORE_DATA
        return 1;
    }
    case ui_restrictions: put(0, ui_restrictions_); break;
    case end_of_job_time: put(0, end_of_job_action_); break;
    case cpu_rate: out.assign(cpu_rate_.begin(), cpu_rate_.end()); break;
    case completion_filter: put(0, completion_filter_); break;
    default: throw FileError(87, "unsupported job information class");
    }
    if (size < out.size()) throw FileError(24, "job information length");
    check(m, data, out.size(), true);
    if (returned) m.check_write(returned, 4);
    m.write(data, out.data(), out.size());
    if (returned) m.write(returned, Dword(out.size()));
    return 1;
}

Va Job::set(Memory& m, Dword kind, Va data, Dword size) {
    auto read = [&](std::size_t length) {
        if (size != length) throw FileError(24, "job information length");
        check(m, data, length, false);
        std::vector<std::byte> bytes(length);
        m.read(data, bytes.data(), length);
        return bytes;
    };
    auto dword = [](const std::vector<std::byte>& bytes, std::size_t offset) {
        Dword value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    };
    std::lock_guard lock(mutex_);
    switch (kind) {
    case basic_limits:
    case extended_limits: {
        const bool extended = kind == extended_limits;
        const auto bytes = read(extended ? 144 : 64);
        const auto flags = dword(bytes, 16);
        // Accepted and reported back. Only the process count, breakaway,
        // kill-on-close and die-on-unhandled-exception limits act here
        // (a child runner always exits on an unhandled exception).
        if (flags & ~(extended ? extended_flags : basic_flags)) throw FileError(87, "invalid job limit flags");
        std::ranges::fill(limits_, std::byte{});
        std::ranges::copy(bytes, limits_.begin());
        return 1;
    }
    case ui_restrictions: {
        const auto value = dword(read(4), 0);
        if (value & ~0x1ffu) throw FileError(87, "invalid UI restrictions");
        ui_restrictions_ = value;
        return 1;
    }
    case end_of_job_time: {
        const auto value = dword(read(4), 0);
        if (value > 1) throw FileError(87, "invalid end-of-job action");
        end_of_job_action_ = value;
        return 1;
    }
    case cpu_rate: {
        const auto bytes = read(8);
        std::memcpy(cpu_rate_.data(), bytes.data(), 8);
        return 1;
    }
    case completion_filter: {
        const auto value = dword(read(4), 0);
        if (value & ~0x7feu) throw FileError(87, "invalid completion filter");
        completion_filter_ = value;
        return 1;
    }
    case completion_port: {
        const auto bytes = read(16);
        Va key{}, port{};
        std::memcpy(&key, bytes.data(), 8);
        std::memcpy(&port, bytes.data() + 8, 8);
        // A null port is accepted and changes nothing. Once associated,
        // the association cannot be changed.
        if (!port) return 1;
        if (port_) throw FileError(87, "job already has a completion port");
        if (!ports_ || !CompletionPorts::owns(port)) throw FileError(6, "not a completion port");
        port_ = ports_->associate(port, key);
        // Processes that are already in the job are announced to the port.
        for (const auto& member : members_)
            if (member.active) post(msg_new_process, member.id);
        return 1;
    }
    default:
        throw FileError(87, "unsupported job information class");
    }
}

} // namespace transmute::win64
