// Shell execution and file operations (ShellExecute(Ex), SHFileOperation)
// following Microsoft Learn. Execution never leaves the guest: programs in
// the prefix start as guest processes, documents open through the guest
// registry's file associations, and anything else reports that no
// association exists. Nothing is handed to the host's Launch Services.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/library_paths.hpp"
#include "win64/runtime/registry.hpp"
#include "win64/gui/message_acp.hpp"

#include <algorithm>
#include <array>
#include <functional>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Text = std::u16string;

constexpr Name shell_exec_names[]{"ShellExecuteW","ShellExecuteA","ShellExecuteExW","ShellExecuteExA",
                                  "SHFileOperationW","SHFileOperationA",
                                  "ExtractIconW","ExtractIconA","ExtractIconExW","ExtractIconExA"};

Text lower(Text text) {
    for (auto& c : text) if (c >= u'A' && c <= u'Z') c += 32;
    return text;
}

Text extension(const Text& path) {
    const auto slash = path.find_last_of(u"\\/");
    const auto dot = path.find_last_of(u'.');
    if (dot == Text::npos || (slash != Text::npos && dot < slash)) return {};
    return lower(path.substr(dot));
}

bool executable(const Text& path) {
    const auto ext = extension(path);
    return ext == u".exe" || ext == u".com";
}

Text quote(const Text& path) {
    return path.find(u' ') == Text::npos ? path : u"\"" + path + u"\"";
}

// Expand %1/%L (the document), %* (all parameters) and %~ in an
// association command line. A command without %1 gets the document appended.
Text expand_command(Text command, const Text& document, const Text& parameters) {
    Text out;
    bool used = false;
    for (std::size_t i = 0; i < command.size(); ++i) {
        if (command[i] != u'%' || i + 1 == command.size()) { out.push_back(command[i]); continue; }
        const auto next = command[++i];
        if (next == u'1' || next == u'l' || next == u'L') { out += document; used = true; }
        else if (next == u'*' || next == u'~') out += parameters;
        else if (next == u'%') out.push_back(u'%');
        else if (next >= u'2' && next <= u'9') {}
        else { out.push_back(u'%'); out.push_back(next); }
    }
    if (!used) out += u" \"" + document + u"\"";
    return out;
}

} // namespace

bool Runtime::shell_exec_export(std::string_view library, std::string_view name) {
    return library == "shell32.dll" && std::ranges::find(shell_exec_names, name) != std::end(shell_exec_names);
}

std::optional<Va> Runtime::shell_exec_api(std::string_view name, Call& c, GuestThread& t) {
    if (std::ranges::find(shell_exec_names, name) == std::end(shell_exec_names)) return std::nullopt;
    const bool wide = name.ends_with('W');
    auto input = [&](Va address) -> Text {
        if (!address) return {};
        return wide ? c.wide(address) : acp::decode(c.narrow(address));
    };

    if (name.starts_with("SHFileOperation")) return file_operation(c, wide);
    if (name.starts_with("ExtractIcon")) return extract_icons(name, c, t, wide);

    // Gather the request from ShellExecute's arguments or SHELLEXECUTEINFO.
    const bool extended = name.starts_with("ShellExecuteEx");
    Va info = extended ? c.arg(0) : 0;
    if (extended && (!info || memory_.read<std::uint32_t>(info) != 112)) { c.error(87); return 0; }
    const auto mask = extended ? memory_.read<std::uint32_t>(info + 4) : 0u;
    Text verb = input(extended ? memory_.read<Va>(info + 16) : c.arg(1));
    Text file = input(extended ? memory_.read<Va>(info + 24) : c.arg(2));
    Text parameters = input(extended ? memory_.read<Va>(info + 32) : c.arg(3));
    Text directory = input(extended ? memory_.read<Va>(info + 40) : c.arg(4));
    const auto show = static_cast<std::uint32_t>(extended ? memory_.read<std::uint32_t>(info + 48) : c.arg(5));
    // Legacy result codes for ShellExecute are HINSTANCE values <= 32.
    auto failed = [&](unsigned error, unsigned legacy) -> Va {
        c.error(error);
        if (extended) { memory_.write<Va>(info + 56, legacy); return 0; }
        return legacy;
    };
    if (mask & 0x4) return failed(1155, 31); // SEE_MASK_IDLIST: no shell namespace items
    if (file.empty()) return failed(2, 2);
    const auto action = lower(verb);
    if (!action.empty() && action != u"open" && action != u"runas" && action != u"edit")
        return failed(1155, 31);

    Text command;
    if (file.find(u"://") != Text::npos || file.starts_with(u"mailto:")) return failed(1155, 31);
    Text resolved = file;
    if (!directory.empty() && file.find(u':') == Text::npos && !file.starts_with(u"\\\\"))
        resolved = directory + (directory.ends_with(u'\\') ? u"" : u"\\") + file;
    try {
        const auto info_file = files_.info(resolved);
        if (info_file.attributes & 0x10) return failed(1155, 31); // folders have no guest shell
    } catch (const FileError&) {
        // A bare program name is searched like CreateProcess does.
        if (!executable(file) && extension(file).empty()) resolved = file + u".exe";
        else if (!executable(file)) return failed(2, 2);
        else resolved = file;
    }
    if (executable(resolved)) {
        command = quote(resolved);
        if (!parameters.empty()) command += u" " + parameters;
    } else {
        // HKCR\.ext -> ProgID -> shell\<verb>\command from the prefix registry.
        const auto ext = extension(resolved);
        const auto progid = ext.empty() ? std::nullopt : registry_.class_string(ext, u"", true);
        const Text key_verb = action.empty() || action == u"runas" ? u"open" : action;
        std::optional<Text> association;
        if (progid && !progid->empty())
            association = registry_.class_string(*progid + u"\\shell\\" + key_verb + u"\\command", u"", true);
        if (!association && !ext.empty())
            association = registry_.class_string(ext + u"\\shell\\" + key_verb + u"\\command", u"", true);
        if (!association || association->empty()) return failed(1155, 31);
        command = expand_command(*association, files_.full_path(resolved), parameters);
    }

    // CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, directory, &si, &pi)
    const auto command_bytes = (command.size() + 1) * 2;
    const auto directory_bytes = (directory.size() + 1) * 2;
    auto storage = scratch(command_bytes + directory_bytes + 104 + 24 + 16);
    const Va command_at = storage.address, directory_at = command_at + command_bytes;
    const Va startup = (directory_at + directory_bytes + 15) & ~Va{15}, process = startup + 104;
    memory_.write(command_at, command.c_str(), command_bytes);
    if (!directory.empty()) memory_.write(directory_at, directory.c_str(), directory_bytes);
    std::array<std::uint8_t, 104> si{};
    si[0] = 104;
    si[60] = 1; // STARTF_USESHOWWINDOW
    const std::uint16_t show_window = static_cast<std::uint16_t>(show);
    std::memcpy(si.data() + 64, &show_window, 2);
    memory_.write(startup, si.data(), si.size());
    const std::array<Va, 10> args{0, command_at, 0, 0, 0, 0, 0, directory.empty() ? 0 : directory_at,
                                  startup, process};
    Call request(memory_, args);
    const auto created = process_.dispatch("CreateProcessW", request).value_or(0);
    if (!created) {
        const auto error = request.error() ? request.error() : 2u;
        return failed(error, error == 2 ? 2 : error == 3 ? 3 : 31);
    }
    const auto process_handle = memory_.read<Va>(process);
    const auto thread_handle = memory_.read<Va>(process + 8);
    auto close = [&](Va handle) {
        const std::array<Va, 1> close_args{handle};
        Call closing(memory_, close_args);
        process_.dispatch("CloseHandle", closing);
    };
    close(thread_handle);
    if (extended) {
        memory_.write<Va>(info + 56, 42);
        if (mask & 0x40) memory_.write<Va>(info + 104, process_handle); // SEE_MASK_NOCLOSEPROCESS
        else close(process_handle);
        return 1;
    }
    close(process_handle);
    return 42;
}

// ExtractIcon and ExtractIconEx: icon groups of a PE file, by position or by
// negative resource identifier. Index -1 asks for the number of groups.
Va Runtime::extract_icons(std::string_view name, Call& c, GuestThread& t, bool wide) {
    const bool extended = name.starts_with("ExtractIconEx");
    const auto file = c.arg(extended ? 0 : 1);
    const auto index = static_cast<std::int32_t>(c.arg(extended ? 1 : 2));
    const Va large = extended ? c.arg(2) : 0, small = extended ? c.arg(3) : 0;
    const auto wanted = extended ? static_cast<std::uint32_t>(c.arg(4)) : 1u;
    if (!file) { c.error(87); return 0; }
    const auto path = wide ? c.wide(file) : acp::decode(c.narrow(file));
    auto storage = scratch(2 * (path.size() + 1));
    memory_.write(storage.address, path.c_str(), 2 * (path.size() + 1));
    const std::array<Va, 3> library{storage.address, 0, LibraryPaths::as_datafile};
    Call loading(memory_, library);
    const auto module = library_api("LoadLibraryExW", loading, t).value_or(0);
    if (!module) {
        c.error(loading.error());
        if (extended) return 0xffffffffu;
        return loading.error() == 193 ? 1 : 0; // 1: not an executable, DLL or icon file
    }
    std::vector<ResourceApi::Listed> groups;
    resources_.list(c, module, 14, 0, 1, true, groups); // RT_GROUP_ICON
    Va result = 0;
    if (index == -1 && !large && !small) result = groups.size();
    else {
        auto load = [&](Va id, Va size) {
            const std::array<Va, 6> args{module, id, 1, size, size, 0};
            Call request(memory_, args);
            return gui_.dispatch("LoadImageW", request).value_or(0);
        };
        for (std::uint32_t i = 0; i < wanted; ++i) {
            Va id = 0;
            Text label;
            if (index < 0) { if (!i) id = -Va(std::int64_t(index)); }
            else if (Va(index) + i < groups.size()) {
                const auto& group = groups[index + i];
                if (auto number = std::get_if<std::uint32_t>(&group)) id = *number;
                else label = std::get<Text>(group);
            }
            if (!id && label.empty()) break;
            auto named = scratch(2 * (label.size() + 1));
            if (!label.empty()) memory_.write(id = named.address, label.c_str(), 2 * (label.size() + 1));
            if (!extended) { result = load(id, 32); break; }
            const Va big = large ? load(id, 32) : 0, little = small ? load(id, 16) : 0;
            if (!big && !little) break;
            if (large) memory_.write(large + 8 * i, big);
            if (small) memory_.write(small + 8 * i, little);
            ++result;
        }
    }
    unload(t, module);
    return result;
}

// SHFileOperation: FO_MOVE 1, FO_COPY 2, FO_DELETE 3, FO_RENAME 4. Source
// and destination are double-NUL lists; wildcards expand in the last
// component. FOF_ALLOWUNDO deletes into C:\$Recycle.Bin.
Va Runtime::file_operation(Call& c, bool wide) {
    const auto op = c.arg(0);
    if (!op) return 0x57; // ERROR_INVALID_PARAMETER as the documented nonzero result
    auto list = [&](Va address) {
        std::vector<Text> items;
        if (!address) return items;
        Va at = address;
        for (;;) {
            Text item = wide ? c.wide(at) : acp::decode(c.narrow(at));
            if (item.empty()) break;
            at += wide ? (item.size() + 1) * 2 : acp::encode(item).size() + 1;
            items.push_back(std::move(item));
        }
        return items;
    };
    const auto function = memory_.read<std::uint32_t>(op + 8);
    const auto sources = list(memory_.read<Va>(op + 16));
    const auto targets = list(memory_.read<Va>(op + 24));
    const auto flags = memory_.read<std::uint16_t>(op + 32);
    memory_.write<std::uint32_t>(op + 36, 0); // fAnyOperationsAborted
    if (function < 1 || function > 4 || sources.empty()) return 0x57;
    if (function != 3 && targets.empty()) return 0x57;
    constexpr std::uint16_t multiple = 1, rename_collision = 8, allow_undo = 0x40, files_only = 0x80,
                            no_recursion = 0x1000;

    auto parent = [](const Text& path) {
        const auto at = path.find_last_of(u'\\');
        return at == Text::npos ? Text{} : path.substr(0, at);
    };
    auto leaf = [](const Text& path) {
        const auto at = path.find_last_of(u'\\');
        return at == Text::npos ? path : path.substr(at + 1);
    };
    auto exists = [&](const Text& path) -> std::optional<FileInfo> {
        try { return files_.info(path); } catch (const FileError&) { return std::nullopt; }
    };
    // Expand a wildcard in the final component into concrete paths.
    auto expand = [&](const Text& source) {
        std::vector<Text> paths;
        const auto name = leaf(source);
        if (name.find_first_of(u"*?") == Text::npos) { paths.push_back(files_.full_path(source)); return paths; }
        const auto base = files_.full_path(parent(source));
        for (const auto& entry : files_.find(source)) {
            if (entry.name == u"." || entry.name == u"..") continue;
            if ((flags & files_only) && (entry.attributes & 0x10)) continue;
            paths.push_back(base + u"\\" + entry.name);
        }
        return paths;
    };
    std::function<void(const Text&, const Text&)> copy_tree = [&](const Text& from, const Text& to) {
        const auto info = files_.info(from);
        if (!(info.attributes & 0x10)) { files_.copy(from, to, false); return; }
        if (!exists(to)) files_.make_directory(to);
        if (flags & no_recursion) return;
        for (const auto& entry : files_.find(from + u"\\*")) {
            if (entry.name == u"." || entry.name == u"..") continue;
            copy_tree(from + u"\\" + entry.name, to + u"\\" + entry.name);
        }
    };
    std::function<void(const Text&)> remove_tree = [&](const Text& path) {
        const auto info = files_.info(path);
        if (!(info.attributes & 0x10)) {
            if (info.attributes & 1) files_.set_attributes(path, info.attributes & ~1u);
            files_.remove(path);
            return;
        }
        for (const auto& entry : files_.find(path + u"\\*")) {
            if (entry.name == u"." || entry.name == u"..") continue;
            remove_tree(path + u"\\" + entry.name);
        }
        files_.remove(path, true);
    };
    auto unique = [&](const Text& wanted) {
        if (!exists(wanted)) return wanted;
        for (unsigned n = 2; n < 10000; ++n) {
            const auto ext = extension(wanted);
            const auto stem = ext.empty() ? wanted : wanted.substr(0, wanted.size() - ext.size());
            Text candidate = stem + u" (" + utf16(std::to_string(n)) + u")" + ext;
            if (!exists(candidate)) return candidate;
        }
        return wanted;
    };

    try {
        std::size_t index = 0;
        for (const auto& source : sources) {
            const auto paths = expand(source);
            if (paths.empty()) return 2;
            for (const auto& path : paths) {
                if (!exists(path)) return 2;
                if (function == 3) {
                    if (flags & allow_undo) {
                        const Text bin = u"C:\\$Recycle.Bin";
                        if (!exists(bin)) files_.make_directory(bin);
                        files_.move(path, unique(bin + u"\\" + leaf(path)));
                    } else remove_tree(path);
                    continue;
                }
                // Destination: per-source with FOF_MULTIDESTFILES, else one
                // target that names a directory (or the new name for one file).
                Text target = (flags & multiple) && index < targets.size() ? targets[index] : targets[0];
                if (function == 4) { // rename in place; a bare name stays in the source folder
                    files_.move(path, target.find(u'\\') == Text::npos ? parent(path) + u"\\" + target
                                                                         : files_.full_path(target));
                    continue;
                }
                target = files_.full_path(target);
                const auto target_info = exists(target);
                const bool into = target_info && (target_info->attributes & 0x10) &&
                                  !(flags & multiple) && (paths.size() > 1 || sources.size() > 1 ||
                                                          lower(target) != lower(path));
                Text destination = into || (sources.size() > 1 && !(flags & multiple))
                                       ? target + u"\\" + leaf(path) : target;
                if (sources.size() > 1 && !(flags & multiple) && !target_info) {
                    files_.make_directory(target); // FOF_NOCONFIRMMKDIR behaviour
                }
                if (lower(destination) == lower(path)) {
                    if (!(flags & rename_collision)) return 0x71; // DE_SAMEFILE
                    destination = unique(destination);
                } else if (exists(destination) && (flags & rename_collision)) destination = unique(destination);
                if (function == 2) copy_tree(path, destination);
                else files_.move(path, destination, true);
            }
            ++index;
        }
    } catch (const FileError& e) {
        return e.code;
    }
    return 0;
}

} // namespace transmute::win64
