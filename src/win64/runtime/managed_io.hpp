#pragma once

#include "win64/managed/managed.hpp"
#include "win64/runtime/files.hpp"

namespace transmute::win64 {

// The same guest file objects back Win32 HANDLEs and System.IO. Keep the
// input length bound aligned with the managed heap budget. No host paths,
// native file descriptors or pinned GC objects escape into the IL engine.
inline managed::FileReply managed_file(Files& files, managed::FileAction action,
                                       std::u16string_view name, std::span<const std::uint8_t> data) {
    using Action = managed::FileAction;
    constexpr Va max_input = 64ull << 20;
    constexpr unsigned share_read = 1, create_always = 2, existing = 3, open_always = 4;
    try {
        if (name.empty() || name.find(u'\0') != name.npos) return {123,{}};
        if (name.size() >= 32768) return {206,{}};
        const auto path = files.absolute(name);
        if (action == Action::Exists)
            return {(files.info(path).attributes & 0x10) ? 5u : 0u,{}};
        if (action == Action::Delete) {
            files.remove(path);
            return {};
        }
        if (action == Action::Read) {
            const auto file = files.open(path,0x80000000u,share_read,existing);
            const auto size = file->size();
            if (size > max_input) return {223,{}}; // ERROR_FILE_TOO_LARGE
            managed::FileReply reply;
            reply.data.resize(size);
            for (std::size_t done = 0; done < size;) {
                const auto count = file->read(reply.data.data()+done,size-done);
                if (!count) return {38,{}}; // truncated after the size query
                done += count;
            }
            return reply;
        }
        const bool encoded = action == Action::AppendEncoded;
        if (!encoded && action != Action::Write && action != Action::Append) return {87,{}};
        if (encoded && (data.empty() || data.front() >= data.size())) return {87,{}};
        // FILE_APPEND_DATA on its own selects atomic O_APPEND positioning.
        const bool append = action != Action::Write;
        const auto file = files.open(path,append ? 4u : 0x40000000u,share_read,
                                     append ? open_always : create_always);
        // Decide under the open object's write-exclusive share. Never infer
        // a preamble from the text bytes or reopen between check and append.
        if (encoded) data = data.subspan(1 + (file->size() ? data.front() : 0));
        if (!data.empty() && file->write(data.data(),data.size()) != data.size()) return {112,{}};
        return {};
    } catch (const FileError& error) {
        return {error.code,{}};
    } catch (const std::bad_alloc&) {
        return {8,{}};
    }
}

// An open cursor captures the guest File, including its access rights,
// byte-range locks and sharing reservation. Reusing the same File also
// keeps seeks independent of path renames and subsequent opens.
inline managed::OpenReply managed_open(Files& files, std::u16string_view name, std::uint32_t access,
                                       std::uint32_t share, std::uint32_t disposition) {
    using Action = managed::StreamAction;
    try {
        if (name.empty() || name.find(u'\0') != name.npos) return {123,{}};
        if (name.size() >= 32768) return {206,{}};
        auto file = files.open(name,access,share,disposition);
        return {0,[file = std::move(file)](Action op, std::int64_t offset,
                                          std::span<std::uint8_t> data) -> managed::StreamReply {
            try {
                switch (op) {
                case Action::Read: return {0,file->read(data.data(),data.size())};
                case Action::Write: return {0,file->write(data.data(),data.size())};
                case Action::SeekBegin: return {0,file->seek(offset,0)};
                case Action::SeekCurrent: return {0,file->seek(offset,1)};
                case Action::SeekEnd: return {0,file->seek(offset,2)};
                case Action::Length: return {0,file->size()};
                case Action::SetLength: file->set_size(offset); return {};
                case Action::Flush: file->flush(); return {};
                }
                return {87,0};
            } catch (const FileError& error) {
                return {error.code,0};
            } catch (const std::bad_alloc&) {
                return {8,0};
            }
        }};
    } catch (const FileError& error) {
        return {error.code,{}};
    } catch (const std::bad_alloc&) {
        return {8,{}};
    }
}

} // namespace transmute::win64
