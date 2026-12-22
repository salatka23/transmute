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
constexpr unsigned allocate = 0x100, ignore = 0x200, from_string = 0x400, from_module = 0x800;
constexpr unsigned from_system = 0x1000, argument_array = 0x2000, missing_message = 317;
constexpr std::size_t narrow_limit = 32767, wide_limit = 64*1024*1024; // characters with the final NUL

// No host message table or guest system DLL is consulted.
constexpr struct { unsigned code; std::string_view text; } descriptions[]{
#include "win64/runtime/messages.inc"
};

// The arguments of the insertions. With an argument array, every value has
// its place in the array. A va_list is read once, front to back: %n names the
// nth value read so far, and one after a width or precision has no number.
struct Arguments {
    Call& c;
    Va list{};       // the array, or the guest's va_list
    bool array{};
    Va cursor{};
    std::size_t last{};
    std::vector<Va> known;

    Arguments(Call& call, Va list, bool array) : c(call), list(list), array(array) {}
    Va next() {
        if (!cursor) cursor = c.memory.read<Va>(list);
        const auto value = c.memory.read<Va>(cursor);
        cursor += 8;
        return value;
    }
    Va numbered(std::size_t n) {
        if (!list) throw FileError(87,"missing message arguments");
        last = std::max(last,n);
        if (array) return c.memory.read<Va>(list+8*(n-1));
        while (known.size() < n) known.push_back(next());
        return known[n-1];
    }
    // `spec` with its stars replaced, and the value it formats.
    std::pair<Text,Va> value(std::size_t n, View spec) {
        Text out;
        bool first = true;
        for (const auto ch : spec) {
            if (ch != u'*') { out += ch; continue; }
            out += widen(std::to_string(std::int32_t(first ? numbered(n) : numbered((array ? last : known.size())+1))));
            first = false;
        }
        return {out,first ? numbered(n) : array ? numbered(last+1) : next()};
    }
    static Text widen(const std::string& text) { return {text.begin(),text.end()}; }
    // The caller continues with the first value that no insertion took.
    void finish() { if (cursor && !array) c.memory.write(list,cursor); }
};

// Text broken into lines shorter than `width`; 255 breaks only where the
// message says so.
struct Lines {
    unsigned width;
    Text text;
    std::size_t start{}, space{Text::npos}; // of the line, and its last space
    void put(char16_t ch) {
        if (ch == u' ') space = text.size();
        text += ch;
        if (!width || width == 255 || text.size()-start < width) return;
        if (space == Text::npos) { text += u"\r\n"; start = text.size(); return; }
        auto from = space;
        while (from > start && text[from-1] == u' ') --from;
        text.replace(from,space+1-from,u"\r\n");
        start = from+2;
        space = Text::npos;
    }
    void put(View more) { for (const auto ch : more) put(ch); }
    void line(View end) {
        text += end;
        start = text.size();
        space = Text::npos;
    }
};

// Composition ends once `room` is full, so later arguments stay unread.
Text compose(Call& c, View input, bool wide, unsigned flags, Arguments& arguments, std::size_t room) {
    Lines out{flags & 255,{}};
    const auto limit = wide ? wide_limit : narrow_limit;
    for (std::size_t i = 0; i < input.size();) {
        const auto ch = input[i++];
        if (ch == u'\r' || ch == u'\n') {
            if (ch == u'\r' && i < input.size() && input[i] == u'\n') ++i;
            if (out.width) out.put(u' ');
            else out.line(u"\r\n");
            continue;
        }
        if (ch != u'%') { out.put(ch); continue; }
        if (i == input.size()) {
            if (!(flags & ignore)) throw FileError(87,"incomplete message escape");
            out.put(ch);
            break;
        }
        const auto next = input[i++];
        if (next == u'0') break;
        if (next == u'n') { out.line(u"\r\n"); continue; }
        if (next == u'r') { out.line(u"\r"); continue; }
        if (next == u't') { out.put(u'\t'); continue; }
        if (flags & ignore) { out.put(u'%'); out.put(next); continue; }
        if (next < u'1' || next > u'9') { out.put(next == u'b' ? u' ' : next); continue; }
        std::size_t index = next-u'0';
        if (i < input.size() && input[i] >= u'0' && input[i] <= u'9') index = 10*index+input[i++]-u'0';
        View spec = u"s";
        if (i < input.size() && input[i] == u'!') {
            const auto end = input.find(u'!',++i);
            if (end == input.npos) throw FileError(87,"missing insertion terminator");
            spec = input.substr(i,end-i);
            i = end+1;
        }
        const auto [form,value] = arguments.value(index,spec);
        const auto text = format_insert(c,form,value,wide);
        if (text.size() >= limit) throw FileError(87,"message too long");
        out.put(text);
        if (out.text.size() >= room) break;
    }
    if (out.text.size() >= limit) throw FileError(87,"message too long");
    return std::move(out.text);
}

std::string_view description(unsigned code) {
    const auto it = std::ranges::lower_bound(descriptions,code,{},[](const auto& row) { return row.code; });
    if (it != std::end(descriptions) && it->code == code) return it->text;
    // An HRESULT made from a Win32 error.
    if (code >> 16 == 0x8007) return description(code & 0xffff);
    return {};
}

Va format(Call& c, VirtualMemory& vm, bool wide, const ModuleMessages& modules) {
    const auto flags = static_cast<unsigned>(c.arg(0));
    const auto id = static_cast<unsigned>(c.arg(2)), language = static_cast<unsigned>(c.arg(3));
    const auto target = c.arg(4);
    const auto capacity = static_cast<unsigned>(c.arg(5));
    if (wide && !target) throw FileError(87,"missing message buffer");
    if (flags & allocate) {
        if (!target) throw FileError(8,"missing message buffer");
        c.memory.write<Va>(target,0);
    }
    Text input;
    // A string takes precedence, then the module, then the system.
    if (flags & from_string) input = wide ? c.wide(c.arg(1),wide_limit) : utf16(c.narrow(c.arg(1),wide_limit));
    else if (flags & (from_module | from_system)) {
        unsigned error = missing_message;
        std::optional<Text> found;
        if (flags & from_module) found = modules(c.arg(1),id,language,error);
        if (!found && (flags & from_system)) {
            found = system_message(id);
            if (!found) error = missing_message;
        }
        if (!found) throw FileError(error,"message not found");
        input = std::move(*found);
    } else throw FileError(87,"no message source");

    Arguments arguments(c,c.arg(6),flags & argument_array);
    const auto text = compose(c,input,wide,flags,arguments,
                              wide && !(flags & allocate) ? capacity : Text::npos);
    arguments.finish();
    const auto bytes = wide ? std::string{} : utf8(text);
    const auto count = wide ? text.size() : bytes.size();
    const auto size = (count+1)*(wide ? 2 : 1);
    if (!wide && size > narrow_limit) throw FileError(87,"message too long");
    const auto payload = wide ? static_cast<const void*>(text.c_str()) : static_cast<const void*>(bytes.c_str());
    if (!count) {
        if (wide && !(flags & allocate) && capacity) c.memory.write<char16_t>(target,0);
        throw FileError(235,"empty message"); // ERROR_NO_WORK_DONE
    }
    if (flags & allocate) {
        const auto ptr = vm.allocate(std::max<Va>(Va{capacity}*(wide ? 2 : 1),size),true);
        if (!ptr) throw FileError(8,"message allocation failed");
        try {
            c.memory.write(ptr,payload,size);
            c.memory.write(target,ptr);
        } catch (...) {
            vm.release(ptr);
            throw;
        }
    } else {
        if (capacity <= count) {
            if (wide && capacity) { // the wide function cuts the text off
                const Text part = text.substr(0,capacity-1);
                c.memory.write(target,part.c_str(),capacity*2);
            }
            throw FileError(122,"short message buffer");
        }
        c.memory.write(target,payload,size);
    }
    return count;
}

} // namespace

std::optional<Text> system_message(unsigned code) {
    const auto text = description(code);
    if (text.empty()) return std::nullopt;
    return Text(text.begin(),text.end())+u"\r\n";
}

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
    case 0xc000012d: return 1455;
    case 0xc0000120: return 995;
    case 0xc0000135: return 126;
    case 0xc0000139: return 127;
    case 0xc000014b: return 109;
    default: return missing_message;
    }
}

Va format_message(Call& call, VirtualMemory& vm, bool wide, const ModuleMessages& modules) {
    try { return format(call,vm,wide,modules); }
    catch (const FileError& e) { call.error(e.code); return 0; }
    catch (const MemoryFault&) { call.error(998); return 0; }
    catch (const std::length_error&) { call.error(234); return 0; }
    catch (const std::out_of_range&) { call.error(87); return 0; }
}

} // namespace transmute::win64
