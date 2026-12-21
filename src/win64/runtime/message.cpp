#include "win64/runtime/message.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/format.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>

namespace transmute::win64 {
namespace {

using Text = std::u16string;
using View = std::u16string_view;
constexpr unsigned allocate = 0x100, ignore = 0x200, from_string = 0x400, module = 0x800;
constexpr unsigned system_table = 0x1000, argument_array = 0x2000, missing_message = 317;
constexpr Va max_message_bytes = 65536;

// Independent English descriptions of Win32 error codes. No host message
// table or guest system DLL is consulted.
View description(unsigned error) {
    switch (error) {
    case 0: return u"Operation completed.";
    case 1: return u"Unsupported function.";
    case 2: return u"File not found.";
    case 3: return u"Directory not found.";
    case 4: return u"Too many open files.";
    case 5: return u"Access denied.";
    case 6: return u"Invalid handle.";
    case 8: case 14: return u"Insufficient memory.";
    case 15: return u"Drive not found.";
    case 18: return u"End of directory.";
    case 32: return u"File sharing conflict.";
    case 38: return u"End of file.";
    case 50: return u"Operation not supported.";
    case 80: case 183: return u"File already exists.";
    case 87: return u"Invalid parameter.";
    case 109: return u"Pipe closed.";
    case 112: return u"Insufficient disk space.";
    case 122: return u"Output buffer too small.";
    case 123: return u"Invalid file name.";
    case 126: return u"Module not found.";
    case 127: return u"Procedure not found.";
    case 145: return u"Directory not empty.";
    case 193: return u"Invalid executable format.";
    case 206: return u"Path too long.";
    case 232: return u"No data available.";
    case 234: return u"Additional data available.";
    case 258: case 1460: return u"Wait timed out.";
    case 267: return u"Invalid directory.";
    case 487: case 998: return u"Invalid memory address.";
    case 995: return u"Operation canceled.";
    case 996: return u"Overlapped operation incomplete.";
    case 997: return u"Operation pending.";
    case 1004: return u"Invalid flags.";
    case 1113: return u"Character conversion failed.";
    case 10050: return u"Network unavailable.";
    case 10093: return u"Windows Sockets not initialized.";
    default: throw FileError(missing_message, "unknown system message");
    }
}

Text insertions(Call& c, View input, bool wide, unsigned flags) {
    Text text;
    Va cursor = 0;
    for (std::size_t i = 0; i < input.size();) {
        if (text.size() >= max_message_bytes) throw FileError(234, "message too long");
        const auto ch = input[i++];
        if (ch != u'%' || i == input.size()) { text += ch; continue; }
        const auto next = input[i++];
        if (next == u'0') break;
        if (next == u'n') { text += u"\r\n"; continue; }
        if (next == u'r') { text += u'\r'; continue; }
        if (next == u't') { text += u'\t'; continue; }
        if (next == u'b') { text += u' '; continue; }
        if (next < u'1' || next > u'9') { text += next; continue; }
        if (flags & ignore) { text += u'%'; text += next; continue; }
        unsigned index = next - u'0';
        if (i < input.size() && input[i] >= u'0' && input[i] <= u'9')
            index = 10*index + input[i++] - u'0';
        if (!cursor) {
            if (!c.arg(6)) throw FileError(87, "missing message arguments");
            cursor = flags & argument_array ? c.arg(6) : c.memory.read<Va>(c.arg(6));
            if (!cursor || cursor > UINT64_MAX - 99*8) throw FileError(87, "invalid message arguments");
        }
        View spec = u"s";
        if (i < input.size() && input[i] == u'!') {
            const auto end = input.find(u'!', ++i);
            if (end == input.npos) throw FileError(87, "missing insertion terminator");
            spec = input.substr(i, end-i);
            i = end+1;
        }
        text += format_insert(c, spec, c.memory.read<Va>(cursor+8*(index-1)), wide);
    }
    return text;
}

Va format(Call& c, VirtualMemory& vm, bool wide) {
    const auto flags = static_cast<unsigned>(c.arg(0));
    const auto id = static_cast<unsigned>(c.arg(2));
    const auto target = c.arg(4);
    const auto capacity = static_cast<unsigned>(c.arg(5));
    const auto source = flags & (from_string | system_table | module);
    if (!source || (flags & ~0x3fffu) || !target ||
        ((flags & from_string) && (source != from_string || !c.arg(1))))
        throw FileError(87, "invalid message flags or pointer");
    Text input;
    // A source string may be as long as the largest message.
    if (source == from_string) input = wide ? c.wide(c.arg(1),max_message_bytes) : utf16(c.narrow(c.arg(1),max_message_bytes));
    else if (source & system_table) {
        input = description(id);
        if (!(flags & 255)) input += u"\r\n";
    } else throw FileError(missing_message, "module message unavailable");

    const auto width = flags & 255;
    if (width && width != 255) throw FileError(50, "message wrapping unavailable");
    if (width == 255) {
        for (std::size_t pos = 0; pos < input.size(); ++pos) {
            if (input[pos] == '\r' && pos+1 < input.size() && input[pos+1] == '\n') input.erase(pos,1);
            if (input[pos] == '\n' || input[pos] == '\r') input[pos] = ' ';
        }
    }
    const auto text = insertions(c, input, wide, flags);
    const auto bytes = wide ? std::string{} : utf8(text);
    const auto count = wide ? text.size() : bytes.size();
    const auto size = (count+1) * (wide ? 2 : 1);
    if (size > max_message_bytes) throw FileError(234, "message too long");
    const auto payload = wide ? static_cast<const void*>(text.c_str()) : static_cast<const void*>(bytes.c_str());
    if (flags & allocate) {
        const auto minimum = Va{capacity} * (wide ? 2 : 1);
        if (minimum > max_message_bytes) throw FileError(234, "allocation too large");
        const auto ptr = vm.allocate(std::max<Va>(minimum,size), true);
        if (!ptr) throw FileError(8, "message allocation failed");
        try {
            c.memory.write(ptr,payload,size);
            c.memory.write(target,ptr);
        } catch (...) {
            vm.release(ptr);
            throw;
        }
    } else {
        if (capacity <= count) throw FileError(122, "short message buffer");
        c.memory.write(target,payload,size);
    }
    return count;
}

} // namespace

unsigned dos_error(unsigned status) {
    if (!status || (status & 0x20000000u)) return status; // customer-defined codes pass through
    if ((status >> 16) == 0xc007 || (status >> 16) == 0x8007) return status & 0xffff;
    switch (status) {
    case 0x102: return 258;
    case 0x103: return 997;
    case 0x80000005: return 234;
    case 0x80000006: return 18;
    case 0xc0000001: return 31;
    case 0xc0000002: return 120;
    case 0xc0000003: case 0xc000000d: case 0xc00000f0: return 87;
    case 0xc0000004: return 24;
    case 0xc0000005: return 998;
    case 0xc0000008: return 6;
    case 0xc000000f: case 0xc0000034: return 2;
    case 0xc0000010: return 1;
    case 0xc0000011: return 38;
    case 0xc0000017: return 8;
    case 0xc0000022: return 5;
    case 0xc0000023: return 122;
    case 0xc0000033: return 123;
    case 0xc0000035: return 183;
    case 0xc000003a: return 3;
    case 0xc0000043: return 32;
    case 0xc000007f: return 112;
    case 0xc00000bb: return 50;
    case 0xc0000101: return 145;
    case 0xc0000103: return 267;
    case 0xc0000120: return 995;
    case 0xc0000135: return 126;
    case 0xc0000139: return 127;
    case 0xc000014b: return 109;
    default: return missing_message;
    }
}

Va format_message(Call& call, VirtualMemory& vm, bool wide) {
    try { return format(call, vm, wide); }
    catch (const FileError& e) { call.error(e.code); return 0; }
    catch (const MemoryFault&) { call.error(998); return 0; }
    catch (const std::length_error&) { call.error(234); return 0; }
    catch (const std::out_of_range&) { call.error(87); return 0; }
}

} // namespace transmute::win64
