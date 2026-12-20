#include "win64/runtime/streams.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/format.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <mutex>

namespace transmute::win64 {
namespace {

constexpr Va failed = ~Va{};
constexpr unsigned read_access = 0x80000000u, write_access = 0x40000000u, append_access = 4;
constexpr std::size_t buffer_size = 16384, max_field = 1u << 20;
constexpr unsigned crt_error(unsigned win32) {
    switch (win32) {
    case 2: case 3: case 15: return 2;  // ENOENT
    case 4: return 24;                 // EMFILE
    case 5: case 32: return 13;         // EACCES
    case 6: return 9;                  // EBADF
    case 8: return 12;                 // ENOMEM
    case 80: case 183: return 17;       // EEXIST
    case 112: return 28;               // ENOSPC
    default: return 22;                // EINVAL
    }
}

// Guest comparators can call back into the CRT, raise exceptions or return
// inconsistent orderings. Heapsort keeps every address within the original
// guest array even for an inconsistent comparator. No host iterator crosses
// the callback boundary.
void sort_guest(Call& c) {
    const auto base = c.arg(0), count = c.arg(1), width = c.arg(2), comparator = c.arg(3);
    if (count < 2) return;
    if (!width || !base || !comparator || count > (UINT64_MAX-base)/width)
        throw FileError(87, "invalid sort range");
    auto less = [&](Va a, Va b) {
        const std::array<Va, 2> args{base + a*width, base + b*width};
        return static_cast<std::int32_t>(c.callback(comparator, args)) < 0;
    };
    auto exchange = [&](Va a, Va b) {
        std::array<std::byte, 4096> left, right;
        for (Va done = 0; done < width;) {
            const auto part = std::min<Va>(left.size(), width-done);
            auto first = base + a*width + done;
            auto second = base + b*width + done;
            c.memory.read(first, left.data(), part);
            c.memory.read(second, right.data(), part);
            c.memory.write(second, left.data(), part);
            c.memory.write(first, right.data(), part);
            done += part;
        }
    };
    auto sift = [&](Va root, Va n) {
        while (root < n/2) {
            auto child = root*2+1;
            if (child+1 < n && less(child, child+1)) ++child;
            if (!less(root, child)) break;
            exchange(root, child);
            root = child;
        }
    };
    for (Va i = count/2; i > 0; --i) sift(i-1, count);
    for (Va n = count; n > 1; --n) {
        exchange(0, n-1);
        sift(0, n-1);
    }
}

std::optional<Va> strings(std::string_view name, Call& c) {
    if (name == "qsort") { sort_guest(c); return 0; }
    if (name == "lstrlenA") return c.arg(0) ? c.narrow(c.arg(0), 1u<<24).size() : 0;
    if (name == "lstrlenW") return c.arg(0) ? c.wide(c.arg(0), 1u<<23).size() : 0;
    if (name == "wsprintfA" || name == "wsprintfW" || name == "wvsprintfA" || name == "wvsprintfW")
        return format_user(c, name.ends_with('W'), name[1] == 'v');
    if (name == "snprintf") {
        const auto cap = c.arg(1);
        const auto text = format_guest(c, c.arg(2), 3);
        if (cap) {
            const auto copied = std::min<Va>(text.size(), cap-1);
            c.memory.write(c.arg(0), text.data(), copied);
            c.memory.write<char>(c.arg(0) + copied, 0);
        }
        return text.size();
    }
    if (name == "strcpy" || name == "strncat") {
        auto dst = c.arg(0);
        const auto src = c.arg(1);
        if (name == "strcpy") {
            const auto text = c.narrow(src, 1u << 24);
            c.memory.write(dst, text.c_str(), text.size()+1);
        } else {
            dst += c.narrow(dst, 1u << 24).size();
            const auto n = c.arg(2);
            for (Va i = 0; i < n; ++i) {
                const auto ch = c.memory.read<char>(src+i);
                if (!ch) break;
                c.memory.write(dst++, ch);
            }
            c.memory.write<char>(dst, 0);
        }
        return c.arg(0);
    }
    if (name == "wcsrchr") {
        const auto text = c.wide(c.arg(0), 1u << 23);
        const auto ch = static_cast<char16_t>(c.arg(1));
        const auto pos = ch ? text.rfind(ch) : text.size();
        return pos == text.npos ? 0 : c.arg(0) + pos*2;
    }
    if (name == "strcspn") {
        const auto text = c.narrow(c.arg(0), 1u << 24);
        return std::min(text.size(), text.find_first_of(c.narrow(c.arg(1))));
    }
    if (name == "CharUpperA") {
        auto upper = [](unsigned char ch) -> unsigned char {
            return ch >= 'a' && ch <= 'z' ? ch - ('a'-'A') : ch;
        };
        const auto ptr = c.arg(0);
        if (ptr < 0x10000) return upper(static_cast<unsigned char>(ptr));
        auto text = c.narrow(ptr, 1u << 24);
        std::transform(text.begin(), text.end(), text.begin(), upper);
        c.memory.write(ptr, text.data(), text.size());
        return ptr;
    }
    return std::nullopt;
}

struct Stream {
    std::shared_ptr<File> file;
    Va handle{};
    bool text{}, eof{};

    int get() {
        if (eof) return -1;
        unsigned char ch;
        if (!file->read(&ch, 1) || (text && ch == 0x1a)) {
            eof = true;
            return -1;
        }
        if (text && ch == '\r') {
            unsigned char next;
            if (file->read(&next, 1)) {
                if (next == '\n') return '\n';
                file->seek(-1, 1);
            }
        }
        return ch;
    }
    int peek() {
        const auto pos = file->seek(0, 1);
        const int ch = get();
        if (ch >= 0) file->seek(pos, 0);
        return ch;
    }
    void write(std::string_view bytes) {
        if (!text) {
            file->write(bytes.data(), bytes.size());
            return;
        }
        std::string converted;
        for (char ch : bytes) {
            if (ch == '\n') converted += '\r';
            converted += ch;
        }
        file->write(converted.data(), converted.size());
    }
    Va transfer(Memory& memory, Va address, Va width, Va count, bool writing) {
        if (!width || !count) return 0;
        if (!address || count > (UINT64_MAX - address) / width)
            throw FileError(87, "overflowing CRT transfer");
        const auto size = width * count;
        std::array<char, buffer_size> bytes;
        Va done = 0;
        while (done < size) {
            const auto part = std::min<Va>(size-done, bytes.size());
            if (writing) {
                memory.read(address + done, bytes.data(), part);
                write(std::string_view(bytes.data(), part));
                done += part;
                continue;
            }
            if (eof) break;
            std::size_t n = 0;
            if (!text) {
                n = file->read(bytes.data(), part);
                if (!n) eof = true;
            } else {
                while (n < part) {
                    const auto ch = get();
                    if (ch < 0) break;
                    bytes[n++] = static_cast<char>(ch);
                }
            }
            if (!n) break;
            memory.write(address + done, bytes.data(), n);
            done += n;
        }
        return done / width;
    }

    Va scan(Call& c) {
        const auto format = c.narrow(c.arg(1));
        auto space = [](int ch) { return ch == ' ' || (ch >= '\t' && ch <= '\r'); };
        auto skip = [&] { while (space(peek())) get(); };
        unsigned assigned = 0;
        for (std::size_t i = 0; i < format.size(); ++i) {
            if (space(format[i])) { skip(); continue; }
            if (format[i] != '%' || format.at(++i) == '%') {
                if (peek() != format[i]) break;
                get();
                continue;
            }
            const bool suppress = format.at(i) == '*';
            if (suppress) ++i;
            std::size_t width = 0;
            while (format.at(i) >= '0' && format[i] <= '9') {
                width = width*10 + format[i++] - '0';
                if (width > max_field) throw FileError(87, "excessive scanf width");
            }
            const bool long_type = format.at(i) == 'l';
            if (long_type) ++i;
            const bool large = long_type && format.at(i) == 'l';
            if (large) ++i;
            const auto kind = format.at(i);
            if (!width) width = kind == 'c' ? 1 : max_field;
            if (kind != 'c') skip();
            const auto pos = file->seek(0, 1);
            std::string token;
            while (token.size() < width) {
                const auto ch = peek();
                if (ch < 0 || (kind != 'c' && space(ch))) break;
                token.push_back(static_cast<char>(get()));
            }
            if (token.empty() || (kind == 'c' && token.size() < width)) break;
            const auto output = suppress ? 0 : c.arg(assigned+2);
            if (kind == 's' || kind == 'c') {
                if (!suppress) c.memory.write(output, token.c_str(), token.size() + (kind == 's'));
            } else {
                char* end = nullptr;
                if (std::string_view("diuxo").find(kind) != std::string_view::npos) {
                    const int base = kind == 'i' ? 0 : kind == 'x' ? 16 : kind == 'o' ? 8 : 10;
                    const auto value = std::strtoull(token.c_str(), &end, base);
                    if (end != token.data() && !suppress) {
                        if (large) c.memory.write<std::uint64_t>(output, value);
                        else c.memory.write<std::uint32_t>(output, value);
                    }
                } else if (kind == 'f' || kind == 'e' || kind == 'g') {
                    const double value = std::strtod(token.c_str(), &end);
                    if (end != token.data() && !suppress) {
                        if (long_type) c.memory.write(output, value);
                        else c.memory.write<float>(output, static_cast<float>(value));
                    }
                } else throw FileError(87, "unsupported scanf conversion");
                const auto used = static_cast<std::size_t>(end - token.data());
                // Numeric fields cannot contain CRLF. Unread suffix bytes
                // retain their exact file position for the next conversion.
                if (used != token.size()) { file->seek(pos + used, 0); eof = false; }
                if (!used) break;
            }
            if (!suppress) ++assigned;
        }
        return !assigned && eof ? failed : assigned;
    }
};

} // namespace

struct Streams::Impl {
    Files& files;
    VirtualMemory& vm;
    std::mutex mutex;
    std::map<Va, Va> errors;
    std::map<int, Stream> descriptors;
    std::map<Va, int> handles;

    Impl(Files& files, VirtualMemory& vm) : files(files), vm(vm) {}

    Va error_cell(Va teb) {
        auto& value = errors[teb];
        if (!value) {
            value = vm.allocate(4, true);
            if (!value) throw std::runtime_error("CRT errno allocation failed");
        }
        return value;
    }

    Va open(Call& c, bool high_level) {
        int fd = 3;
        while (descriptors.contains(fd)) ++fd;
        if (fd >= 2048) throw FileError(4, "CRT file table full");
        const auto path = utf16(c.narrow(c.arg(0)));
        unsigned access = 0, disposition = 3;
        bool text;
        if (high_level) {
            const auto mode = c.narrow(c.arg(1), 32);
            if (mode.empty() || (mode.front() != 'r' && mode.front() != 'w' && mode.front() != 'a') ||
                mode.find_first_not_of("btx+", 1) != mode.npos ||
                (mode.find('b') != mode.npos && mode.find('t') != mode.npos))
                throw FileError(87, "invalid CRT open mode");
            text = mode.find('b') == mode.npos;
            const bool update = mode.find('+') != mode.npos;
            if (mode.front() == 'r' || update) access |= read_access;
            if (mode.front() == 'a') { access |= append_access; disposition = 4; }
            else if (mode.front() == 'w') { access |= write_access; disposition = mode.find('x') == mode.npos ? 2 : 1; }
            else if (update) access |= write_access;
        } else {
            const auto flags = static_cast<unsigned>(c.arg(1));
            const bool create = flags & 0x100, truncate = flags & 0x200;
            if ((flags & 3) == 3 || (flags & 0xc000) == 0xc000 || ((flags & 3) == 0 && truncate))
                throw FileError(87, "invalid CRT open flags");
            if ((flags & 3) != 1) access |= read_access;
            if (flags & 3) access |= (flags & 8) && !truncate ? append_access : write_access;
            disposition = create ? flags & 0x400 ? 1 : truncate ? 2 : 4 : truncate ? 5 : 3;
            text = !(flags & 0x8000);
        }
        Stream stream{files.open(path, access, 3, disposition), 0, text, false};
        if (high_level) {
            const auto ptr = vm.allocate(48, true);
            if (!ptr) throw FileError(8, "FILE allocation failed");
            c.memory.write<unsigned>(ptr+24, access & read_access ? (access & ~read_access ? 0x80 : 1) : 2);
            c.memory.write(ptr+28, fd);
            stream.handle = ptr;
            handles.emplace(ptr, fd);
        }
        const auto result = high_level ? stream.handle : static_cast<Va>(fd);
        descriptors.emplace(fd, std::move(stream));
        return result;
    }

    static Va stat(Call& c, const FileInfo& info) {
        const auto output = c.arg(1);
        c.memory.write(output, std::array<std::byte, 56>{});
        const auto type = info.attributes & 0x10 ? 0x4000u : 0x8000u;
        c.memory.write<std::uint16_t>(output+6, type | (info.attributes & 1 ? 0400 : 0600));
        c.memory.write<std::uint16_t>(output+8, 1);
        c.memory.write(output+24, info.size);
        auto seconds = [](Va ticks) { return static_cast<std::int64_t>(ticks / 10000000) - 11644473600ll; };
        c.memory.write(output+32, seconds(info.access_time));
        c.memory.write(output+40, seconds(info.write_time));
        c.memory.write(output+48, seconds(info.creation_time));
        return 0;
    }

    std::optional<Va> call(std::string_view name, Call& c, Va teb) {
        if (name == "_errno") return error_cell(teb);
        if (name == "fopen" || name == "_open") return open(c, name == "fopen");
        if (name == "_stat64") return stat(c, files.info(utf16(c.narrow(c.arg(0)))));
        if (name == "rename") { files.move(utf16(c.narrow(c.arg(0))), utf16(c.narrow(c.arg(1)))); return 0; }
        if (name == "remove") { files.remove(utf16(c.narrow(c.arg(0)))); return 0; }
        if (name == "_fileno") {
            if (auto found=handles.find(c.arg(0));found!=handles.end()) return found->second;
            return std::nullopt; // Standard descriptors use the CRT's _iob array.
        }
        int fd = 0;
        if (name.front() == '_') fd = static_cast<int>(c.arg(0));
        else {
            const unsigned index = name == "fread" || name == "fwrite" ? 3 : name == "fgets" ? 2 :
                                   name == "fputs" || name == "fputc" ? 1 : 0;
            const auto found = handles.find(c.arg(index));
            if (found == handles.end()) {
                // Standard FILE pointers are owned by the console CRT.
                if (name == "fflush" || name == "fputs" || name == "fputc" || name == "fgetc")
                    return std::nullopt;
                throw FileError(6, "invalid FILE pointer");
            }
            fd = found->second;
        }
        const auto item = descriptors.find(fd);
        if (item == descriptors.end()) throw FileError(6, "invalid CRT descriptor");
        auto& stream = item->second;
        if (name == "fclose" || name == "_close") {
            if (stream.handle) {
                handles.erase(stream.handle);
                vm.release(stream.handle);
            }
            descriptors.erase(item);
            return 0;
        }
        if (name == "fflush") return 0; // unbuffered FILE writes
        if (name == "fread" || name == "fwrite")
            return stream.transfer(c.memory, c.arg(0), c.arg(1), c.arg(2), name == "fwrite");
        if (name == "_read" || name == "_write")
            return stream.transfer(c.memory, c.arg(1), 1, static_cast<unsigned>(c.arg(2)), name == "_write");
        if (name == "fseek" || name == "_lseek" || name == "rewind") {
            const auto pos = name == "rewind" ? stream.file->seek(0, 0)
                : stream.file->seek(static_cast<std::int32_t>(c.arg(1)), c.arg(2));
            stream.eof = false;
            return name == "_lseek" ? pos : 0;
        }
        if (name == "ftell") return stream.file->seek(0, 1);
        if (name == "_filelength") return stream.file->size();
        if (name == "feof") return stream.eof;
        if (name == "fgetc") return static_cast<Va>(stream.get());
        if (name == "fputc") {
            const auto ch = static_cast<unsigned char>(c.arg(0));
            stream.write(std::string(1, static_cast<char>(ch)));
            return ch;
        }
        if (name == "fputs") { stream.write(c.narrow(c.arg(0), 1u << 24)); return 0; }
        if (name == "fgets") {
            const auto cap = static_cast<int>(c.arg(1));
            if (cap <= 0) throw FileError(87, "invalid fgets count");
            int i = 0;
            while (i < cap - 1) {
                const auto ch = stream.get();
                if (ch < 0) break;
                c.memory.write<char>(c.arg(0) + i++, static_cast<char>(ch));
                if (ch == '\n') break;
            }
            if (!i && cap > 1) return 0;
            c.memory.write<char>(c.arg(0) + i, 0);
            return c.arg(0);
        }
        if (name == "fscanf") return stream.scan(c);
        if (name == "fprintf") {
            const auto text = format_guest(c, c.arg(1), 2);
            stream.write(text);
            return text.size();
        }
        return std::nullopt;
    }
};

Streams::Streams(Files& files, VirtualMemory& vm) : impl_(std::make_unique<Impl>(files, vm)) {}
Streams::~Streams() = default;

bool Streams::supports(std::string_view name) {
    static constexpr std::string_view names[]{
        "lstrlenA", "lstrlenW", "qsort", "snprintf", "wsprintfA", "wsprintfW", "wvsprintfA", "wvsprintfW",
        "CharUpperA", "strcpy", "strncat",
        "strcspn", "wcsrchr", "_errno", "_stat64", "_open", "_close", "_read", "_write", "_lseek",
        "_fileno", "_filelength", "fopen", "fclose", "fflush", "fgetc", "fgets", "fputc", "fputs", "fread",
        "fwrite", "fseek", "ftell", "feof", "rewind", "fprintf", "fscanf", "rename", "remove"};
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

std::optional<Va> Streams::dispatch(std::string_view name, Call& c, Va teb) {
    if (!supports(name)) return std::nullopt;
    try {
        if (auto result = strings(name, c)) return result;
        std::lock_guard lock(impl_->mutex);
        return impl_->call(name, c, teb);
    } catch (const FileError& e) {
        std::lock_guard lock(impl_->mutex);
        c.memory.write(impl_->error_cell(teb), crt_error(e.code));
        if (name == "fopen" || name == "fread" || name == "fwrite" || name == "fgets") return 0;
        return failed;
    }
}

} // namespace transmute::win64
