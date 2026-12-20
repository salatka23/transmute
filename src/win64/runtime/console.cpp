#include "win64/runtime/console.hpp"

#include "win64/abi/call.hpp"
#include "win64/cancellation.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace transmute::win64 {
namespace {
using Dword = std::uint32_t;
using Word = std::uint16_t;
using Name = std::string_view;
using Lock = std::unique_lock<std::mutex>;
constexpr unsigned columns = 80, rows = 25, cells = columns*rows;
constexpr unsigned max_records = 65536, max_text = 1u << 20;
constexpr unsigned processed = 1, line_mode = 2, echo = 4, wrap = 2;
constexpr unsigned generic_read = 0x90000001u, generic_write = 0x50000002u;
constexpr Name global_api[]{
    "AllocConsole","FreeConsole","GetConsoleCP","SetConsoleCP","GetConsoleOutputCP","SetConsoleOutputCP",
    "GetConsoleTitleA","GetConsoleTitleW","SetConsoleTitleA","SetConsoleTitleW"
};
constexpr Name handle_api[]{
    "GetConsoleMode","SetConsoleMode","GetConsoleScreenBufferInfo","GetLargestConsoleWindowSize",
    "SetConsoleCursorPosition","SetConsoleTextAttribute","GetConsoleCursorInfo","SetConsoleCursorInfo",
    "ReadConsoleOutputCharacterW","FillConsoleOutputCharacterW","WriteConsoleOutputCharacterW",
    "ReadConsoleOutputAttribute","FillConsoleOutputAttribute","WriteConsoleOutputAttribute",
    "GetNumberOfConsoleInputEvents","PeekConsoleInputW","ReadConsoleInputW","WriteConsoleInputW",
    "FlushConsoleInputBuffer","ReadConsoleA","ReadConsoleW","WriteConsoleA","WriteConsoleW"
};

struct Event {
    Word type, padding;
    Dword down;
    Word repeat, key, scan;
    char16_t ch;
    Dword state;
};
static_assert(sizeof(Event) == 20 && offsetof(Event,ch) == 14);

unsigned coordinate(Va packed) {
    const auto x = Word(packed), y = Word(packed >> 16);
    if (x >= columns || y >= rows) throw FileError(87,"invalid console coordinate");
    return y*columns+x;
}
void require(bool allowed) {
    if (!allowed) throw FileError(5,"insufficient console handle rights");
}
void check_count(Call& call, unsigned index) {
    call.memory.check_write(call.arg(index),sizeof(Dword));
}
Va report(Call& call, unsigned index, std::size_t count) {
    call.memory.write(call.arg(index),static_cast<Dword>(count));
    return 1;
}
} // namespace

struct Console::Impl {
    std::mutex mutex;
    std::condition_variable changed;
    std::function<void()> wake;
    std::shared_ptr<std::atomic_bool> signaled = std::make_shared<std::atomic_bool>(false);
    bool detached{};
    std::u16string title;
    Dword input_cp{65001}, output_cp{65001}, input_mode{0xf7}, output_mode{processed|wrap};

    std::array<char16_t,cells> text;
    std::array<Word,cells> attributes;
    unsigned cursor{};
    Word color{7};
    std::array<Dword,2> cursor_info{25,1};

    std::deque<Event> events;
    std::u16string edit, line;
    std::string pending_bytes;

    Impl() {
        text.fill(' ');
        attributes.fill(color);
    }

    // Locks on process handles and on the shared thread monitor are never
    // held while waiting for input. The monitor predicate itself is atomic.
    void publish(Lock& lock) {
        signaled->store(!events.empty() || !line.empty() || !pending_bytes.empty() || detached);
        changed.notify_all();
        auto notify = wake;
        lock.unlock();
        if (notify) notify();
    }

    void check_active(Cancellation& stop) const {
        if (stop.stop_requested() || detached) throw FileError(995,"console read cancelled");
    }

    void await_input(Lock& lock, Cancellation& stop) {
        changed.wait(lock,[&] { return detached || stop.stop_requested() || !events.empty(); });
        check_active(stop);
    }

    void scroll() {
        if (cursor < cells) return;
        std::move(text.begin()+columns,text.end(),text.begin());
        std::move(attributes.begin()+columns,attributes.end(),attributes.begin());
        std::fill_n(text.end()-columns,columns,u' ');
        std::fill_n(attributes.end()-columns,columns,color);
        cursor -= columns;
    }
    void cell(char16_t ch) {
        text[cursor] = ch;
        attributes[cursor] = color;
        if (cursor%columns != columns-1 || (output_mode & wrap)) ++cursor;
        scroll();
    }
    void put(char16_t ch) {
        if (output_mode & processed) {
            switch (ch) {
            case '\a': return; // No audio device is attached.
            case '\r': cursor -= cursor%columns; return;
            case '\n': cursor += columns; scroll(); return;
            case '\b': if (cursor) --cursor; return;
            case '\t':
                for (auto spaces=8-cursor%8; spaces; --spaces) cell(' ');
                return;
            }
        }
        cell(ch);
    }

    Va output(Name name, Call& c, Dword access) {
        auto& m = c.memory;
        if (name == "WriteConsoleW" || name == "WriteConsoleA" || name == "WriteFile") {
            require(access & generic_write);
            if (c.arg(4)) throw FileError(87,"invalid console write options");
            const auto count = Dword(c.arg(2));
            if (count > max_text) throw FileError(8,"console write too large");
            if (c.arg(3)) check_count(c,3);
            std::u16string bytes;
            if (name == "WriteConsoleW") {
                bytes.resize(count);
                if (count) m.read(c.arg(1),bytes.data(),2*count);
            } else {
                std::string narrow(count,0);
                if (count) m.read(c.arg(1),narrow.data(),count);
                bytes = Text::decode_bytes(output_cp,narrow);
            }
            for (auto ch : bytes) put(ch);
            return c.arg(3) ? report(c,3,count) : 1;
        }
        if (name.starts_with("ReadConsoleOutput") || name.starts_with("WriteConsoleOutput") ||
            name.starts_with("FillConsoleOutput")) {
            const bool read = name.starts_with("Read"), fill = name.starts_with("Fill");
            require(access & (read ? generic_read : generic_write));
            const auto start = coordinate(c.arg(3));
            const auto n = std::min(Dword(c.arg(2)),cells-start);
            check_count(c,4);
            auto transfer = [&](auto* buffer) {
                using T = std::remove_pointer_t<decltype(buffer)>;
                if (read) m.write(c.arg(1),buffer+start,n*sizeof(T));
                else if (fill) std::fill_n(buffer+start,n,static_cast<T>(c.arg(1)));
                else m.read(c.arg(1),buffer+start,n*sizeof(T));
            };
            if (name.ends_with("Attribute")) transfer(attributes.data());
            else transfer(text.data());
            return report(c,4,n);
        }
        require(access & generic_read);
        if (name == "GetConsoleScreenBufferInfo") {
            const std::array<Word,11> info{
                columns,rows,Word(cursor%columns),Word(cursor/columns),color,
                0,0,columns-1,rows-1,columns,rows};
            m.write(c.arg(1),info);
        } else if (name == "SetConsoleCursorPosition") cursor = coordinate(c.arg(1));
        else if (name == "SetConsoleTextAttribute") color = Word(c.arg(1));
        else if (name == "GetConsoleCursorInfo") m.write(c.arg(1),cursor_info);
        else if (name == "SetConsoleCursorInfo") {
            auto value = m.read<std::array<Dword,2>>(c.arg(1));
            if (!value[0] || value[0] > 100) throw FileError(87,"invalid cursor size");
            value[1] = !!value[1];
            cursor_info = value;
        } else if (name == "GetLargestConsoleWindowSize") return columns | (rows << 16);
        else throw FileError(6,"not a console input handle");
        return 1;
    }

    // Convert whole key events only as the stream consumer needs them.
    // Repeats remain in the queue, while a completed line may span reads.
    void cook(Lock& lock, Cancellation& stop, unsigned limit) {
        const bool lines = input_mode & line_mode;
        while (line.empty() && pending_bytes.empty()) {
            await_input(lock,stop);
            while (!events.empty()) {
                auto& event = events.front();
                if (event.type != 1 || !event.down || !event.ch || !event.repeat) {
                    events.pop_front();
                    continue;
                }
                const auto ch = event.ch;
                if (!--event.repeat) events.pop_front();
                if (!lines) {
                    line += ch;
                    if (line.size() == limit) break;
                    continue;
                }
                if (ch == '\r') {
                    if (input_mode & echo) { put('\r'); put('\n'); }
                    edit += u"\r\n";
                    line.swap(edit);
                    break;
                }
                if (ch == '\b' && (input_mode & processed)) {
                    if (!edit.empty()) {
                        edit.pop_back();
                        if (input_mode & echo) { put('\b'); put(' '); put('\b'); }
                    }
                    continue;
                }
                if (input_mode & echo) put(ch);
                edit += ch;
                if (edit.size() == 32766) { line.swap(edit); break; }
            }
            signaled->store(!events.empty() || !line.empty() || !pending_bytes.empty());
        }
    }

    Va input(Lock& lock, Name name, Call& c, Dword access, Cancellation& stop) {
        auto& m = c.memory;
        if (name == "WriteConsoleInputW") {
            require(access & generic_write);
            const auto count = Dword(c.arg(2));
            check_count(c,3);
            if (count > max_records-events.size()) throw FileError(8,"console input queue full");
            std::vector<Event> records(count);
            if (count) m.read(c.arg(1),records.data(),count*sizeof(Event));
            events.insert(events.end(),records.begin(),records.end());
            report(c,3,count);
            publish(lock);
            return 1;
        }
        require(access & generic_read);
        if (name == "GetNumberOfConsoleInputEvents") return report(c,1,events.size());
        if (name == "FlushConsoleInputBuffer") {
            events.clear(); line.clear(); edit.clear(); pending_bytes.clear();
            signaled->store(false);
            return 1;
        }
        if (name == "ReadConsoleInputW" || name == "PeekConsoleInputW") {
            const auto count = Dword(c.arg(2));
            check_count(c,3);
            if (!count) return report(c,3,0);
            if (name == "ReadConsoleInputW") await_input(lock,stop);
            const auto n = std::min<std::size_t>(events.size(),count);
            if (n) {
                std::vector<Event> records(events.begin(),events.begin()+n);
                m.write(c.arg(1),records.data(),records.size()*sizeof(Event));
                if (name == "ReadConsoleInputW") events.erase(events.begin(),events.begin()+n);
            }
            signaled->store(!events.empty() || !line.empty() || !pending_bytes.empty());
            return report(c,3,n);
        }
        if (name != "ReadConsoleW" && name != "ReadConsoleA" && name != "ReadFile")
            throw FileError(6,"not a console output handle");
        if (c.arg(4)) throw FileError(50,"extended console input controls unavailable");
        const auto count = Dword(c.arg(2));
        if (count > max_text) throw FileError(8,"console read too large");
        check_count(c,3);
        if (!count) return report(c,3,0);
        const bool wide = name == "ReadConsoleW";
        m.check_write(c.arg(1),count*(wide ? 2 : 1));
        cook(lock,stop,count);
        std::size_t n;
        if (wide) {
            if (!pending_bytes.empty()) {
                line = Text::decode_bytes(input_cp,pending_bytes);
                pending_bytes.clear();
            }
            n = std::min<std::size_t>(line.size(),count);
            m.write(c.arg(1),line.data(),2*n);
            line.erase(0,n);
        } else {
            if (pending_bytes.empty()) {
                pending_bytes = Text::encode_bytes(input_cp,line);
                line.clear();
            }
            n = std::min<std::size_t>(pending_bytes.size(),count);
            m.write(c.arg(1),pending_bytes.data(),n);
            pending_bytes.erase(0,n);
        }
        signaled->store(!events.empty() || !line.empty() || !pending_bytes.empty());
        return report(c,3,n);
    }
};

Console::Console() : impl_(std::make_unique<Impl>()) {}
Console::~Console() = default;

bool Console::global(Name name) {
    return name.find("Console") != name.npos && std::ranges::find(global_api,name) != std::end(global_api);
}
bool Console::supports(Name name) {
    return name.find("Console") != name.npos &&
           (global(name) || std::ranges::find(handle_api,name) != std::end(handle_api));
}

Console::Device Console::device(Call& c, bool wide) {
    auto path = wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
    if (path.starts_with(u"\\\\.\\") || path.starts_with(u"\\\\?\\")) path.erase(0,4);
    if (path.size() > 7) return Device::none;
    for (auto& ch : path) if (ch >= 'a' && ch <= 'z') ch -= 'a'-'A';
    if (path == u"CONIN$") return Device::input;
    if (path == u"CONOUT$") return Device::output;
    if (path == u"CON") {
        const auto mask = Dword(c.arg(1)) & 0xc0000000u;
        if (mask == 0x80000000u) return Device::input;
        if (mask == 0x40000000u) return Device::output;
        throw FileError(87,"ambiguous console direction");
    }
    return Device::none;
}

void Console::detach() {
    Lock lock(impl_->mutex);
    impl_->detached = true;
    impl_->publish(lock);
}

WaitSource Console::wait_source(std::function<void()> wake) {
    Lock lock(impl_->mutex);
    impl_->wake = std::move(wake);
    return {[flag=impl_->signaled] { return flag->load(); }};
}

Va Console::settings(Name name, Call& c) {
    Lock lock(impl_->mutex);
    if (impl_->detached) throw FileError(6,"detached console");
    if (name.ends_with("CP")) {
        auto& cp = name.ends_with("OutputCP") ? impl_->output_cp : impl_->input_cp;
        if (name.starts_with("Get")) return cp;
        const auto value = Dword(c.arg(0));
        if (!Text::valid_code_page(value)) throw FileError(87,"unsupported console code page");
        cp = value;
        return 1;
    }
    const bool wide = name.ends_with('W');
    if (name.starts_with("SetConsoleTitle")) {
        impl_->title = wide ? c.wide(c.arg(0)) : Text::decode_bytes(impl_->input_cp,c.narrow(c.arg(0)));
        return 1;
    }
    const auto capacity = Dword(c.arg(1));
    auto write = [&](const auto& text) -> Va {
        if (text.size() >= capacity) return 0;
        c.memory.write(c.arg(0),text.c_str(),(text.size()+1)*sizeof(text[0]));
        return text.size();
    };
    return wide ? write(impl_->title) : write(Text::encode_bytes(impl_->input_cp,impl_->title));
}

Va Console::invoke(Name name, Call& c, Device device, unsigned access, Cancellation& stop) {
    const bool input = device == Device::input;
    std::optional<Cancellation::Wake> interrupt;
    if (input && (name.starts_with("Read") || name.starts_with("Wait")))
        interrupt.emplace(stop,[this] {
            std::lock_guard lock(impl_->mutex);
            impl_->changed.notify_all();
        });
    Lock lock(impl_->mutex);
    if (impl_->detached) throw FileError(6,"detached console");
    if (name == "GetFileType") return 2;
    if (name == "GetConsoleMode" || name == "SetConsoleMode") {
        require(access & generic_read);
        auto& mode = input ? impl_->input_mode : impl_->output_mode;
        if (name == "GetConsoleMode") c.memory.write(c.arg(1),mode);
        else {
            const auto value = Dword(c.arg(1));
            if ((input && (value & echo) && !(value & line_mode)) || (value & ~(input ? 0xffu : 3u)))
                throw FileError(87,"unsupported console mode");
            mode = value;
        }
        return 1;
    }
    if (name.starts_with("WaitForSingleObject")) {
        if (!input) throw FileError(6,"console wait needs input");
        require(access & (generic_read | 0x100000));
        const auto timeout = Dword(c.arg(1));
        const auto ready = [&] { return stop.stop_requested() || impl_->signaled->load(); };
        if (timeout == UINT32_MAX) impl_->changed.wait(lock,ready);
        else if (!impl_->changed.wait_for(lock,std::chrono::milliseconds(timeout),ready)) return 258;
        impl_->check_active(stop);
        return 0;
    }
    return input ? impl_->input(lock,name,c,access,stop) : impl_->output(name,c,access);
}

} // namespace transmute::win64
