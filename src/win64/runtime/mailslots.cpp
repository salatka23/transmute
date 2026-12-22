#include "win64/runtime/mailslots.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
constexpr Word aborted = 995, timed_out = 121, forever = 0xffffffff;
constexpr std::u16string_view prefix = u"\\\\.\\mailslot\\";
constexpr std::string_view operations[]{"CreateMailslotA","CreateMailslotW","GetMailslotInfo","SetMailslotInfo"};

struct Slot {
    std::u16string name;
    Word longest{}, timeout{};
    std::deque<std::vector<std::byte>> messages;
};
struct Handle {
    std::shared_ptr<Slot> slot; // held by the reader
    std::weak_ptr<Slot> target; // where a writer sends
    Word flags{};
};

} // namespace

struct Mailslots::Impl {
    using Lock = std::unique_lock<std::mutex>;
    std::mutex mutex;
    std::condition_variable changed;
    std::map<Va,Handle> handles;
    Va next{first};
    bool stopping{};

    Handle& get(Va token) {
        const auto it = handles.find(token);
        if (it == handles.end()) throw FileError(6,"mailslot handle");
        return it->second;
    }
    Va add(Handle handle) {
        if (handles.size() >= (limit-first)/4) throw FileError(4,"mailslot handles");
        while (handles.contains(next)) next = next+4 >= limit ? first : next+4;
        const auto token = next;
        next = next+4 >= limit ? first : next+4;
        handles.emplace(token,std::move(handle));
        return token;
    }
    std::shared_ptr<Slot> find(std::u16string_view name) {
        for (const auto& [token,handle] : handles)
            if (handle.slot && handle.slot->name == name) return handle.slot;
        return {};
    }
    static Word inherited(Call& c, Va security) {
        return security && c.memory.read<Word>(security+16) ? 1 : 0;
    }

    std::optional<Va> open(std::string_view name, Call& c) {
        const bool create = name.starts_with("CreateMailslot");
        const auto text = c.arg(0);
        if (!text) {
            if (create) throw FileError(3,"missing mailslot name");
            return std::nullopt;
        }
        auto key = fold_case(name.ends_with('W') ? c.wide(text) : utf16(c.narrow(text)));
        const bool ours = key.starts_with(prefix) && key.size() > prefix.size();
        if (!create) {
            if (!ours) return std::nullopt;
            const auto slot = find(key);
            if (!slot) throw FileError(2,"mailslot not found");
            Handle writer;
            writer.target = slot;
            writer.flags = inherited(c,c.arg(3));
            return add(std::move(writer));
        }
        if (!ours) throw FileError(123,"mailslot name");
        if (find(key)) throw FileError(183,"mailslot exists");
        Handle reader;
        reader.flags = inherited(c,c.arg(3));
        reader.slot = std::make_shared<Slot>(Slot{std::move(key),Word(c.arg(1)),Word(c.arg(2)),{}});
        return add(std::move(reader));
    }

    // (file, buffer, bytes, count*, OVERLAPPED*)
    Va read(Lock& lock, Call& c, const std::shared_ptr<Slot>& slot) {
        const auto count = c.arg(3);
        if (count) c.memory.write<Word>(count,0);
        if (!slot) throw FileError(87,"reading from a mailslot writer");
        const auto ready = [&] { return stopping || !slot->messages.empty(); };
        if (slot->timeout == forever) changed.wait(lock,ready);
        else if (!changed.wait_for(lock,std::chrono::milliseconds(slot->timeout),ready)) throw FileError(timed_out,"no message");
        if (stopping) throw FileError(aborted,"process terminating");
        const auto& message = slot->messages.front();
        if (message.size() > Word(c.arg(2))) throw FileError(122,"message is longer than the buffer");
        const auto size = message.size();
        if (size) c.memory.write(c.arg(1),message.data(),size);
        slot->messages.pop_front();
        if (count) c.memory.write(count,Word(size));
        if (const auto overlap = c.arg(4)) c.memory.write(overlap,std::array<Va,2>{0,size});
        return 1;
    }
    Va write(Call& c, const Handle& handle) {
        const auto count = c.arg(3);
        if (count) c.memory.write<Word>(count,0);
        if (handle.slot) throw FileError(5,"writing to a mailslot reader");
        const auto slot = handle.target.lock();
        if (!slot) throw FileError(2,"mailslot closed");
        const auto size = Word(c.arg(2));
        if (slot->longest && size > slot->longest) throw FileError(87,"message is too long");
        std::vector<std::byte> message(size);
        if (size) c.memory.read(c.arg(1),message.data(),size);
        slot->messages.push_back(std::move(message));
        changed.notify_all();
        if (count) c.memory.write(count,size);
        if (const auto overlap = c.arg(4)) c.memory.write(overlap,std::array<Va,2>{0,size});
        return 1;
    }

    Va duplicate(Call& c) { // (process, handle, process, handle*, access, inherit, options)
        const auto self = [](Va process) { return process == UINT64_MAX; };
        if (!self(c.arg(0)) || !self(c.arg(2))) throw FileError(6,"mailslot of another process");
        auto copy = get(c.arg(1));
        copy.flags = Word(c.arg(5)) ? 1 : 0;
        const auto token = add(std::move(copy));
        try { c.memory.write(c.arg(3),token); }
        catch (...) { handles.erase(token); throw; }
        if (c.arg(6) & 1) handles.erase(c.arg(1));
        return 1;
    }

    Va invoke(Lock& lock, std::string_view name, Call& c) {
        if (name == "DuplicateHandle") return duplicate(c);
        auto& handle = get(c.arg(0));
        auto& m = c.memory;
        if (name == "CloseHandle") {
            if (handle.flags & 2) return c.protected_close();
            handles.erase(c.arg(0));
            return 1;
        }
        if (name == "ReadFile") return read(lock,c,std::shared_ptr(handle.slot));
        if (name == "WriteFile") return write(c,handle);
        if (name == "GetFileType") { c.error(0); return 0; } // FILE_TYPE_UNKNOWN
        if (name == "FlushFileBuffers") return 1;
        if (name == "GetHandleInformation") { m.write(c.arg(1),handle.flags); return 1; }
        if (name == "SetHandleInformation") {
            const auto mask = Word(c.arg(1));
            if (mask & ~3u) throw FileError(87,"mailslot handle flags");
            handle.flags = (handle.flags & ~mask) | (Word(c.arg(2)) & mask);
            return 1;
        }
        if (!handle.slot) throw FileError(87,"not the reader of a mailslot");
        auto& slot = *handle.slot;
        if (name == "SetMailslotInfo") { slot.timeout = Word(c.arg(1)); return 1; }
        if (name == "GetMailslotInfo") {
            const auto next = slot.messages.empty() ? forever : Word(slot.messages.front().size());
            const Word values[]{slot.longest,next,Word(slot.messages.size()),slot.timeout};
            for (unsigned i = 0; i < 4; ++i) if (c.arg(i+1)) m.write(c.arg(i+1),values[i]);
            return 1;
        }
        throw FileError(1,"not a mailslot operation");
    }
};

Mailslots::Mailslots() : impl_(std::make_unique<Impl>()) {}
Mailslots::~Mailslots() { request_stop(); }

void Mailslots::request_stop() {
    std::lock_guard lock(impl_->mutex);
    impl_->stopping = true;
    impl_->changed.notify_all();
}

bool Mailslots::supports(std::string_view name) {
    return std::ranges::find(operations,name) != std::end(operations);
}

std::optional<Va> Mailslots::dispatch(std::string_view name, Call& c) {
    const bool create = name.starts_with("CreateMailslot"), open = create || name == "CreateFileW" || name == "CreateFileA";
    const bool info = name.ends_with("MailslotInfo");
    if (!open && !info && !owns(c.arg(name == "DuplicateHandle" ? 1 : 0))) return std::nullopt;
    try {
        Impl::Lock lock(impl_->mutex);
        if (impl_->stopping) throw FileError(aborted,"process terminating");
        return open ? impl_->open(name,c) : impl_->invoke(lock,name,c);
    } catch (const FileError& e) { c.error(e.code); }
    catch (const MemoryFault&) { c.error(998); }
    catch (const std::bad_alloc&) { c.error(8); }
    return open ? UINT64_MAX : 0;
}

} // namespace transmute::win64
