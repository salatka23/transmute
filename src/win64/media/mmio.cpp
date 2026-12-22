#include "win64/media/core.hpp"
#include "win64/media/wave.hpp"

#include <algorithm>

// winmm's buffered files: mmioOpen and the RIFF chunk functions.
//
// An HMMIO is the address of the file's MMIOINFO, which I/O procedures
// receive and update. The buffer holds the file from lBufOffset on: valid up
// to pchEndRead, written up to pchNext when the DIRTY flag is set.
namespace transmute::win64::media {
namespace {

#pragma pack(push, 1)
struct Info { // MMIOINFO
    Dword flags, code;
    Va procedure;
    Dword error;
    Va task;
    Long size;
    Va buffer, next, end_read, end_write;
    Long offset, disk;
    std::array<Dword, 3> extra;
    Dword reserved[2];
    Va handle;
};
struct Chunk { // MMCKINFO
    Dword id, size, type, data, flags;
};
#pragma pack(pop)
static_assert(sizeof(Info) == 100 && sizeof(Chunk) == 20);

enum Message : Dword { do_read, do_write, do_seek, do_open, do_close, do_write_flush, do_rename };
enum Origin : Dword { from_start, from_here, from_end };

constexpr Dword file_not_found = 257, out_of_memory = 258, cannot_open = 259, cannot_close = 260, cannot_read = 261, cannot_write = 262,
                cannot_seek = 263, cannot_expand = 264, chunk_not_found = 265, unbuffered = 266, path_not_found = 267,
                access_denied = 268, sharing_violation = 269;
constexpr Dword mode_mask = 3, share_mask = 0x70, parse = 0x100, erase = 0x200, create = 0x1000, exist = 0x4000,
                own_buffer = 0x10000, temporary = 0x20000, dirty = 0x10000000;
constexpr Dword code_dos = fourcc('D', 'O', 'S', ' '), code_mem = fourcc('M', 'E', 'M', ' '), code_riff = fourcc('R', 'I', 'F', 'F'),
                code_list = fourcc('L', 'I', 'S', 'T');
constexpr Long default_buffer = 8192;

struct File {
    explicit File(Context& x) : block(x, sizeof(Info)) {}
    Scratch block;
    std::optional<Scratch> buffer;
    bool wide{}; // how the procedure wants names
};
struct Installed { Dword code; Va procedure; bool wide; };
struct Files : State {
    std::map<Va, std::shared_ptr<File>> open;
    std::vector<Installed> procedures; // newest last
};

Dword open_error(Dword win32) {
    switch (win32) {
    case 2: return file_not_found;
    case 3: return path_not_found;
    case 5: return access_denied;
    case 32: return sharing_violation;
    default: return cannot_open;
    }
}

// Guest text for the duration of a call.
Scratch hold(Context& x, const std::u16string& text, bool wide) {
    Scratch s(x, 4 * text.size() + 2);
    put_text(x.memory, s, 4 * text.size() + 1, text, wide);
    return s;
}

// FOURCC_DOS: files on disk. The handle is in adwInfo[0].
Va disk_file(Context& x, Va at, Dword message, Va first, Va second, bool wide) {
    auto info = x.memory.read<Info>(at);
    Scratch cell(x, 1100);
    const auto transfer = [&](Name function) -> Long {
        if (!Dword(x.kernel(function, info.extra[0], first, Dword(second), Va(cell), 0))) return -1;
        const auto n = x.memory.read<Dword>(cell);
        info.disk += n;
        x.memory.write(at + offsetof(Info, disk), info.disk);
        return Long(n);
    };
    switch (message) {
    case do_open: {
        if (!first) { // the program opened the file
            const auto here = Dword(x.kernel("SetFilePointer", info.extra[0], 0, 0, from_here));
            if (here == ~0u) return cannot_open;
            x.memory.write(at + offsetof(Info, disk), here);
            return 0;
        }
        const auto name = x.text(first, wide);
        const auto path = hold(x, name, true);
        Va target = path;
        if (!(info.flags & create) && name.find_first_of(u"\\/:") == name.npos && Dword(x.kernel("SearchPathW", 0, path, 0, 520, Va(cell), 0)))
            target = cell;
        const Dword mode = info.flags & mode_mask, sharing = info.flags & share_mask;
        const Dword access = mode == 0 ? 0x80000000 : mode == 1 ? 0x40000000 : 0xc0000000;
        const Dword share = sharing == 0x10 ? 0 : sharing == 0x20 ? 1 : sharing == 0x30 ? 2 : 3;
        const auto handle = x.kernel("CreateFileW", target, access, share, 0, info.flags & create ? 2 : 3, 0x80, 0);
        if (handle == ~Va{}) return open_error(x.call.error());
        x.memory.write(at + offsetof(Info, extra), Dword(handle));
        return 0;
    }
    case do_close: return first & 0x10 || Dword(x.kernel("CloseHandle", info.extra[0])) ? 0 : cannot_close; // MMIO_FHOPEN
    case do_read: return Va(std::int64_t(transfer("ReadFile")));
    case do_write: case do_write_flush: return Va(std::int64_t(transfer("WriteFile")));
    case do_seek: {
        const auto to = Dword(x.kernel("SetFilePointer", info.extra[0], Dword(first), 0, Dword(second)));
        if (to != ~0u) x.memory.write(at + offsetof(Info, disk), to);
        return Va(std::int64_t(Long(to)));
    }
    case do_rename: {
        const auto from = hold(x, x.text(first, wide), true), to = hold(x, x.text(second, wide), true);
        return Dword(x.kernel("MoveFileW", from, to)) ? 0 : open_error(x.call.error());
    }
    }
    return 0;
}
Va DiskFile(Context& x) { return disk_file(x, x.arg(0), x.u32(1), x.arg(2), x.arg(3), false); }
Va MemoryFile(Context&) { return 0; } // all of it is in the buffer

Va disk_procedure(Context& x) { return x.core.service("media", "DiskFile"); }
Va memory_procedure(Context& x) { return x.core.service("media", "MemoryFile"); }

// Works on a file's MMIOINFO; the copy in the guest is current around calls
// of the procedure.
class Access {
    Context& x;
    std::shared_ptr<File> file;
    Va at;
    void copy(Va to, Va from, Long count) {
        const auto bytes = read_array<Byte>(x.memory, from, count);
        x.memory.write(to, bytes.data(), bytes.size());
    }
public:
    Info info;

    Access(Context& c, std::shared_ptr<File> f) : x(c), file(std::move(f)), at(file->block), info(c.memory.read<Info>(at)) {}

    void store() { x.memory.write(at, info); }
    Va send(Dword message, Va first, Va second) {
        store();
        const Va result = info.procedure == disk_procedure(x) ? disk_file(x, at, message, first, second, file->wide)
                                                              : x.guest(info.procedure, {at, message, first, second});
        info = x.memory.read<Info>(at);
        return result;
    }
    bool in_memory() const { return info.code == code_mem; }
    Long position() const { return info.offset + Long(info.next - info.buffer); }

    Dword flush() {
        if (!(info.flags & dirty) || in_memory()) return 0;
        const auto end = std::max(info.next, info.end_read);
        const auto count = Dword(end - info.buffer);
        if (count) {
            if (info.disk != info.offset && Long(send(do_seek, info.offset, from_start)) == -1) return cannot_seek;
            if (Dword(send(do_write, info.buffer, count)) != count) return cannot_write;
        }
        info.end_read = end;
        info.flags &= ~dirty;
        return 0;
    }
    // Starts over with an empty buffer at the current position.
    Dword empty() {
        const auto to = position();
        if (const auto e = flush()) return e;
        info.offset = to;
        info.next = info.end_read = info.buffer;
        return 0;
    }
    Dword at_offset() { return info.disk == info.offset || Long(send(do_seek, info.offset, from_start)) != -1 ? 0 : cannot_seek; }
    Dword fill() {
        if (const auto e = empty()) return e;
        if (const auto e = at_offset()) return e;
        const auto got = Long(send(do_read, info.buffer, info.size));
        if (got < 0) return cannot_read;
        info.end_read = info.buffer + std::min(got, info.size);
        return 0;
    }

    Long read(Va out, Long count) {
        Long done = 0;
        while (done < count) {
            const auto ready = info.end_read > info.next ? Long(std::min<Va>(info.end_read - info.next, count - done)) : 0;
            if (ready) {
                copy(out + done, info.next, ready);
                info.next += ready;
                done += ready;
                continue;
            }
            if (in_memory()) break;
            if (count - done >= info.size) { // past the buffer
                if (empty() || at_offset()) return -1;
                const auto got = Long(send(do_read, out + done, count - done));
                if (got < 0) return done ? done : -1;
                info.offset += got;
                done += got;
                break;
            }
            if (fill()) return -1;
            if (info.end_read == info.buffer) break;
        }
        return done;
    }
    bool read_exactly(Va out, Long count) { return read(out, count) == count; }

    // Makes room behind the end of a memory file.
    bool grow() {
        if (!info.extra[0] || !file->buffer) return false;
        const Long size = info.size + Long(info.extra[0]);
        if (size < info.size) return false;
        Scratch larger(x, size);
        copy(larger, info.buffer, info.size);
        const auto move = Va(larger) - info.buffer;
        info.buffer += move;
        info.next += move;
        info.end_read += move;
        info.size = size;
        info.end_write = info.buffer + size;
        file->buffer = std::move(larger);
        return true;
    }
    Long write(Va in, Long count) {
        Long done = 0;
        while (done < count) {
            const auto room = info.end_write > info.next ? Long(std::min<Va>(info.end_write - info.next, count - done)) : 0;
            if (room && (in_memory() || count - done < info.size || info.next != info.buffer)) {
                copy(info.next, in + done, room);
                info.next += room;
                info.end_read = std::max(info.end_read, info.next);
                info.flags |= dirty;
                done += room;
                continue;
            }
            if (in_memory()) {
                if (!grow()) return -1;
                continue;
            }
            if (empty()) return -1;
            if (count - done < info.size) continue;
            if (at_offset() || Long(send(do_write, in + done, count - done)) != count - done) return -1;
            info.offset += count - done;
            done = count;
        }
        return done;
    }

    Long seek(Long offset, Dword origin) {
        Long to = offset;
        if (origin == from_here) to = position() + offset;
        else if (origin == from_end) {
            if (in_memory()) {
                to = Long(info.end_read - info.buffer) - offset;
            } else {
                if (flush()) return -1;
                const auto size = Long(send(do_seek, 0, from_end));
                if (size == -1) return -1;
                to = size - offset;
            }
        } else if (origin != from_start) {
            return -1;
        }
        if (to < 0) return -1;
        if (in_memory() ? to <= info.size : to >= info.offset && to <= info.offset + Long(std::max(info.next, info.end_read) - info.buffer)) {
            info.end_read = std::max(info.end_read, info.next);
            info.next = info.buffer + (to - info.offset);
            return to;
        }
        if (in_memory() || flush() || Long(send(do_seek, to, from_start)) == -1) return -1;
        info.offset = to;
        info.next = info.end_read = info.buffer;
        return to;
    }

    void use(Va buffer, Long size) {
        info.buffer = info.next = info.end_read = buffer;
        info.size = size;
        info.end_write = buffer + size;
    }
    void allocate(Long size) {
        file->buffer.emplace(x, size);
        info.flags |= own_buffer;
        use(*file->buffer, size);
    }
    void free() {
        file->buffer.reset();
        info.flags &= ~own_buffer;
    }
    // What a program may change through mmioSetInfo and mmioAdvance.
    void take(const Info& from) {
        info.flags = from.flags;
        info.next = from.next;
        info.end_read = from.end_read;
        info.end_write = from.end_write;
    }
};

std::shared_ptr<File> find(Context& x, unsigned argument = 0) {
    const auto& open = x.core.state<Files>().open;
    const auto it = open.find(x.arg(argument));
    return it == open.end() ? nullptr : it->second;
}

const Installed* installed(Context& x, Dword code) {
    const auto& all = x.core.state<Files>().procedures;
    const auto it = std::find_if(all.rbegin(), all.rend(), [&](const auto& p) { return p.code == code; });
    return it == all.rend() ? nullptr : &*it;
}

// The type of an element of a compound file, "path.ext+element", is that of
// the compound file.
Dword code_of(const std::u16string& name) {
    const auto path = name.substr(0, name.rfind(u'+'));
    const auto dot = path.find_last_of(u".\\/:");
    if (dot == path.npos || path[dot] != u'.' || path.size() - dot > 5) return 0;
    Byte code[4]{' ', ' ', ' ', ' '};
    for (std::size_t i = dot + 1; i < path.size(); ++i) {
        const auto c = path[i];
        code[i - dot - 1] = Byte(c >= u'a' && c <= u'z' ? c - 32 : c);
    }
    return first_dword({code[0], code[1], code[2], code[3]});
}

struct Procedure { Dword code; Va address; bool wide; };
Procedure choose(Context& x, Dword code, Va procedure, const std::optional<std::u16string>& name) {
    if (procedure) return {code, procedure, false};
    if (!code) {
        if (name) {
            const auto type = code_of(*name);
            if (const auto* p = type ? installed(x, type) : nullptr) return {type, p->procedure, p->wide};
            return {code_dos, disk_procedure(x), true};
        }
        code = code_mem;
    }
    if (const auto* p = installed(x, code)) return {code, p->procedure, p->wide};
    if (code == code_dos) return {code, disk_procedure(x), true};
    if (code == code_mem) return {code, memory_procedure(x), true};
    return {code, 0, false};
}

// mmioOpen's services on names: PARSE, EXIST, DELETE and GETTEMP.
Va name_service(Context& x, Va out, const std::u16string& name, Dword flags, bool wide, Dword& error) {
    constexpr std::size_t limit = 128;
    const auto text = hold(x, name, true);
    Scratch full(x, 2 * 1024);
    if (flags & erase) {
        if (Dword(x.kernel("DeleteFileW", text))) return 1;
        error = file_not_found;
        return 0;
    }
    if (flags & temporary) {
        Scratch folder(x, 2 * 520);
        x.memory.write(full, u"mmi", 8);
        const Va path = full + 16;
        if (!Dword(x.kernel("GetTempPathW", 512, folder)) || !Dword(x.kernel("GetTempFileNameW", folder, full, 0, path))) {
            error = cannot_open;
            return 0;
        }
        put_text(x.memory, out, limit, x.text(path, true), wide);
        return 1;
    }
    if (flags & exist && Dword(x.kernel("GetFileAttributesW", text)) == ~0u) {
        error = file_not_found;
        return 0;
    }
    if (!Dword(x.kernel("GetFullPathNameW", text, 1000, full, 0))) {
        error = file_not_found;
        return 0;
    }
    const auto path = x.text(full, true);
    const bool fits = path.size() < limit;
    if (fits || wide) put_text(x.memory, out, limit, path, wide);
    if (!fits) error = out_of_memory;
    return fits;
}

template<bool Wide> Va mmioOpen(Context& x) {
    const auto name = x.arg(0) ? std::optional(x.text(x.arg(0), Wide)) : std::nullopt;
    const auto given = x.arg(1) ? x.memory.read<Info>(x.arg(1)) : Info{};
    const auto flags = x.u32(2);
    Dword error = 0;
    const auto done = [&](Va result) {
        if (x.arg(1)) x.memory.write(x.arg(1) + offsetof(Info, error), error);
        return result;
    };
    if (flags & (parse | exist | erase | temporary)) {
        if (!name) { error = mm_bad_param; return done(0); }
        return done(name_service(x, x.arg(0), *name, flags, Wide, error));
    }
    const auto p = choose(x, given.code, given.procedure, name);
    if (!p.address || (!name && p.code == code_dos && !given.extra[0])) { error = p.address ? file_not_found : mm_bad_param; return done(0); }
    auto file = std::make_shared<File>(x);
    file->wide = p.wide;
    const Va handle = file->block;
    Info fresh{};
    fresh.flags = flags & ~own_buffer;
    fresh.code = p.code;
    fresh.procedure = p.address;
    fresh.task = x.kernel("GetCurrentThreadId");
    fresh.extra = given.extra;
    fresh.handle = handle;
    x.memory.write(handle, fresh);
    Access a(x, file);
    auto size = std::max<Long>(given.size, 0);
    if (!size && flags & own_buffer) size = default_buffer;
    if (given.buffer || !size) a.use(given.buffer, size);
    else a.allocate(size);
    if (a.in_memory() && !(flags & create)) a.info.end_read = a.info.end_write;
    {
        std::optional<Scratch> text;
        if (name) text.emplace(hold(x, *name, p.wide));
        error = Dword(a.send(do_open, text ? Va(*text) : 0, 0));
    }
    if (error) return done(0);
    a.info.offset = a.info.disk;
    a.store();
    x.core.state<Files>().open[handle] = file;
    return done(handle);
}

Va mmioClose(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    Access a(x, file);
    const auto flushed = a.flush();
    const auto closed = Dword(a.send(do_close, x.u32(1), 0));
    x.core.state<Files>().open.erase(x.arg(0));
    return flushed ? flushed : closed;
}

Va mmioRead(Context& x) {
    const auto file = find(x);
    if (!file) return Va(-1);
    Access a(x, file);
    const auto n = a.read(x.arg(1), x.i32(2));
    a.store();
    return Va(std::int64_t(n));
}
Va mmioWrite(Context& x) {
    const auto file = find(x);
    if (!file) return Va(-1);
    Access a(x, file);
    const auto n = a.write(x.arg(1), x.i32(2));
    a.store();
    return Va(std::int64_t(n));
}
Va mmioSeek(Context& x) {
    const auto file = find(x);
    if (!file) return Va(-1);
    Access a(x, file);
    const auto to = a.seek(x.i32(1), x.u32(2));
    a.store();
    return Va(std::int64_t(to));
}

Va mmioGetInfo(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    if (!x.arg(1)) return mm_bad_param;
    x.memory.write(x.arg(1), Access(x, file).info);
    return 0;
}
Va mmioSetInfo(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    if (!x.arg(1)) return mm_bad_param;
    Access a(x, file);
    a.take(x.memory.read<Info>(x.arg(1)));
    a.store();
    return 0;
}

Va mmioSetBuffer(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    const auto size = x.i32(2);
    if (size < 0) return mm_bad_param;
    Access a(x, file);
    if (const auto e = a.empty()) return e;
    a.free();
    if (x.arg(1) || !size) a.use(x.arg(1), size);
    else a.allocate(size);
    a.store();
    return 0;
}

Va mmioFlush(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    Access a(x, file);
    const auto e = x.u32(1) & 0x10 && !a.in_memory() ? a.empty() : a.flush(); // MMIO_EMPTYBUF
    a.store();
    return e;
}

Va mmioAdvance(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    Access a(x, file);
    if (!a.info.size) return unbuffered;
    if (x.arg(1)) a.take(x.memory.read<Info>(x.arg(1)));
    const bool writing = x.u32(2) & 1;
    Dword e = 0;
    if (!a.in_memory()) e = writing ? a.empty() : a.fill();
    else if (writing && a.info.next >= a.info.end_write && !a.grow()) e = cannot_expand;
    a.store();
    if (x.arg(1)) x.memory.write(x.arg(1), a.info);
    return e;
}

Va mmioSendMessage(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    return Access(x, file).send(x.u32(1), x.arg(2), x.arg(3));
}

template<bool Wide> Va mmioInstallIOProc(Context& x) {
    const auto code = x.u32(0), flags = x.u32(2);
    auto& all = x.core.state<Files>().procedures;
    if (flags & 0x10000) { // MMIO_INSTALLPROC
        if (!x.arg(1)) return 0;
        all.push_back({code, x.arg(1), Wide || flags & 0x01000000}); // MMIO_UNICODEPROC
        return x.arg(1);
    }
    if (flags & 0x60000) { // MMIO_REMOVEPROC, MMIO_FINDPROC
        const auto it = std::find_if(all.rbegin(), all.rend(), [&](const auto& p) { return p.code == code; });
        if (it != all.rend()) {
            const auto procedure = it->procedure;
            if (flags & 0x20000) all.erase(std::next(it).base());
            return procedure;
        }
        if (flags & 0x40000) return code == code_dos ? disk_procedure(x) : code == code_mem ? memory_procedure(x) : 0;
    }
    return 0;
}

template<bool Wide> Va mmioRename(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return mm_bad_param;
    const auto from = x.text(x.arg(0), Wide), to = x.text(x.arg(1), Wide);
    const auto given = x.arg(2) ? x.memory.read<Info>(x.arg(2)) : Info{};
    const auto p = choose(x, given.code, given.procedure, from);
    if (!p.address) return mm_bad_param;
    auto file = std::make_shared<File>(x);
    file->wide = p.wide;
    Info info{};
    info.code = p.code;
    info.procedure = p.address;
    info.extra = given.extra;
    x.memory.write(Va(file->block), info);
    const auto a = hold(x, from, p.wide), b = hold(x, to, p.wide);
    return Dword(Access(x, file).send(do_rename, a, b));
}

template<bool Wide> Va mmioStringToFOURCC(Context& x) {
    const auto text = x.arg(0) ? x.text(x.arg(0), Wide) : std::u16string{};
    Byte c[4]{' ', ' ', ' ', ' '};
    for (std::size_t i = 0; i < 4 && i < text.size(); ++i)
        c[i] = Byte(x.u32(1) & 0x10 && text[i] >= u'a' && text[i] <= u'z' ? text[i] - 32 : text[i]); // MMIO_TOUPPER
    return first_dword({c[0], c[1], c[2], c[3]});
}

// ---- Chunks ------------------------------------------------------------

constexpr bool holds_chunks(Dword id) { return id == code_riff || id == code_list; }

Va mmioDescend(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    if (!x.arg(1)) return mm_bad_param;
    const auto flags = x.u32(3) & 0x70;
    const auto wanted = x.memory.read<Chunk>(x.arg(1));
    const auto id = flags & 0x20 ? code_riff : flags & 0x40 ? code_list : flags & 0x10 ? wanted.id : 0;
    const auto type = flags & 0x60 ? wanted.type : 0;
    Dword end = ~0u;
    if (x.arg(2)) {
        const auto parent = x.memory.read<Chunk>(x.arg(2));
        end = parent.data + parent.size;
    }
    Access a(x, file);
    Scratch cell(x, 16);
    Dword error = 0;
    for (;;) {
        const auto at = Dword(a.position());
        if (at >= end || !a.read_exactly(cell, 8)) { error = chunk_not_found; break; }
        const auto head = x.memory.read<std::array<Dword, 2>>(cell);
        Chunk c{head[0], head[1], 0, at + 8, 0};
        if (holds_chunks(c.id)) {
            if (!a.read_exactly(cell, 4)) { error = chunk_not_found; break; }
            c.type = x.memory.read<Dword>(cell);
        }
        x.memory.write(x.arg(1), c);
        if ((!id || c.id == id) && (!type || c.type == type)) break;
        const auto next = std::uint64_t(c.data) + c.size + (c.size & 1);
        if (next > 0x7fffffff || a.seek(Long(next), from_start) < 0) { error = chunk_not_found; break; }
    }
    a.store();
    return error;
}

Va mmioAscend(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    if (!x.arg(1)) return mm_bad_param;
    auto c = x.memory.read<Chunk>(x.arg(1));
    Access a(x, file);
    Dword error = 0;
    if (c.flags & dirty) { // made by mmioCreateChunk: pad it and set its size
        const auto here = a.position();
        const auto size = Dword(here) - c.data;
        Scratch cell(x, 8);
        x.memory.write(cell, std::array<Dword, 2>{size, 0});
        if (size & 1 && a.write(cell + 4, 1) != 1) error = cannot_write;
        if (!error && size != c.size) {
            if (a.seek(Long(c.data - 4), from_start) < 0) error = cannot_seek;
            else if (a.write(cell, 4) != 4) error = cannot_write;
            else if (a.seek(Long(here + (size & 1)), from_start) < 0) error = cannot_seek;
            c.size = size;
        }
        c.flags &= ~dirty;
        x.memory.write(x.arg(1), c);
    } else if (a.seek(Long(c.data + c.size + (c.size & 1)), from_start) < 0) {
        error = cannot_seek;
    }
    a.store();
    return error;
}

Va mmioCreateChunk(Context& x) {
    const auto file = find(x);
    if (!file) return mm_bad_handle;
    if (!x.arg(1)) return mm_bad_param;
    auto c = x.memory.read<Chunk>(x.arg(1));
    const auto flags = x.u32(2);
    if (flags & 0x20) c.id = code_riff;
    if (flags & 0x40) c.id = code_list;
    Access a(x, file);
    c.data = Dword(a.position()) + 8;
    c.flags = dirty;
    x.memory.write(x.arg(1), c);
    const Long size = holds_chunks(c.id) ? 12 : 8;
    const bool ok = a.write(x.arg(1), size) == size;
    a.store();
    return ok ? 0 : cannot_write;
}

} // namespace

#define MMIO(name) {"winmm.dll", #name, name}
#define MMIO_TEXT(name) {"winmm.dll", #name "A", name<false>}, {"winmm.dll", #name "W", name<true>}
std::span<const Export> mmio_exports() {
    static constexpr Export exports[] = {
        MMIO_TEXT(mmioOpen), MMIO(mmioClose), MMIO(mmioRead), MMIO(mmioWrite), MMIO(mmioSeek), MMIO(mmioGetInfo), MMIO(mmioSetInfo),
        MMIO(mmioSetBuffer), MMIO(mmioFlush), MMIO(mmioAdvance), MMIO(mmioSendMessage), MMIO_TEXT(mmioInstallIOProc),
        MMIO_TEXT(mmioRename), MMIO_TEXT(mmioStringToFOURCC), MMIO(mmioDescend), MMIO(mmioAscend), MMIO(mmioCreateChunk),
        {"media", "DiskFile", DiskFile}, {"media", "MemoryFile", MemoryFile},
    };
    return exports;
}

} // namespace transmute::win64::media
