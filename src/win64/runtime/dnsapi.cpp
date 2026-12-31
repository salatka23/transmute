// DNSAPI.DLL: queries, record lists, message parsing and name checks, from
// the Microsoft Learn windns.h reference, RFC 1035 and the RFC of each
// record type.
//
// The private network has no DNS server: literal addresses, "localhost" and
// the guest host name resolve, and any other query times out as it does on
// a machine whose servers never answer. In host mode queries go through the
// macOS resolver configuration. DnsQueryEx always completes synchronously,
// which its contract allows, so its completion callback is never needed.
#include "win64/runtime/darwin_framework.hpp"
#include "win64/runtime/resolver.hpp"
#include "win64/runtime/service_table.hpp"

#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <netdb.h>
#include <resolv.h>

#include <algorithm>
#include <array>
#include <vector>

namespace transmute::win64 {
namespace {

// <resolv.h> defines res_ninit() and the others as macros for these.
TM_FUNCTION(libresolv.9, res_9_ninit);
TM_FUNCTION(libresolv.9, res_9_ndestroy);
TM_FUNCTION(libresolv.9, res_9_nquery);

using Bytes = std::span<const std::uint8_t>;
using Word = std::uint16_t;
using Dword = std::uint32_t;
constexpr std::string_view D = "dnsapi.dll";
constexpr unsigned invalid_name = 123, invalid_parameter = 87, more_data = 234, timed_out = 1460, no_memory = 14,
    server_failure = 9002, name_error = 9003, no_records = 9501, bad_packet = 9502,
    non_rfc_name = 9556, invalid_name_char = 9560, no_dns_servers = 9852;
enum Charset : unsigned { Unicode = 1, Utf8 = 2, Ansi = 3 };

// How one record type maps between its wire form and DNS_RECORD.Data.
// Fields appear in wire order. n: domain name, s: character string (both
// pointers in the structure); 1, 2, 4: integers; a: four raw bytes;
// 6: sixteen raw bytes. A tail holds the rest of the record: T a counted
// array of strings, B a blob with a 16-bit length, R a blob with a 32-bit
// length.
struct Field { char kind; std::uint8_t offset; };
struct Layout {
    std::vector<Field> fields;
    unsigned size;             // structure bytes before the tail
    char tail = 0;
    unsigned length_offset = 0;
};
const Layout& layout(Word type) {
    static const Layout address{{{'a',0}},4}, host{{{'n',0}},8}, pair{{{'n',0},{'n',8}},16},
        soa{{{'n',0},{'n',8},{'4',16},{'4',20},{'4',24},{'4',28},{'4',32}},40},
        exchange{{{'2',8},{'n',0}},16}, text{{},8,'T'}, address6{{{'6',0}},16},
        key{{{'2',0},{'1',2},{'1',3}},8,'B',4}, service{{{'2',8},{'2',10},{'2',12},{'n',0}},16},
        naptr{{{'2',0},{'2',2},{'s',8},{'s',16},{'s',24},{'n',32}},40}, option{{},4,'B',0}, raw{{},4,'R',0};
    switch (type) {
    case 1: return address;
    case 2: case 3: case 4: case 5: case 7: case 8: case 9: case 12: case 39: return host;
    case 6: return soa;
    case 13: case 16: case 19: case 20: return text;
    case 14: case 17: return pair;
    case 15: case 18: case 21: return exchange;
    case 25: case 43: case 48: return key;
    case 28: return address6;
    case 33: return service;
    case 35: return naptr;
    case 41: return option;
    default: return raw;
    }
}

struct Record {
    std::string name;
    Word type{};
    Dword flags{}, ttl{};      // flags without the character set
    std::vector<Dword> numbers;
    std::vector<std::string> strings;
    std::vector<std::uint8_t> blob;
};

std::string lower(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c += 32;
    return text;
}
std::string trim_dots(std::string text) {
    while (text.ends_with('.')) text.pop_back();
    return lower(std::move(text));
}
bool same_data(const Record& a, const Record& b) {
    return a.type == b.type && a.numbers == b.numbers && a.blob == b.blob &&
           std::ranges::equal(a.strings,b.strings,{},trim_dots,trim_dots) &&
           trim_dots(a.name) == trim_dots(b.name);
}

struct BadPacket {};

class Reader {
public:
    Reader(Bytes message, std::size_t at) : message_(message), at_(at) {}
    std::size_t position() const { return at_; }
    void seek(std::size_t at) { at_ = at; }
    std::uint32_t integer(unsigned width) {
        need(width);
        std::uint32_t value = 0;
        while (width--) value = value << 8 | message_[at_++];
        return value;
    }
    Bytes take(std::size_t n) {
        need(n);
        at_ += n;
        return message_.subspan(at_-n,n);
    }
    std::string string() {
        const auto bytes = take(integer(1));
        return {bytes.begin(),bytes.end()};
    }
    // Compression pointers must point backwards, which also rules out loops.
    std::string name() {
        std::string out;
        auto at = at_, limit = at_;
        bool jumped = false;
        for (;;) {
            if (at >= message_.size()) throw BadPacket{};
            const auto length = message_[at++];
            if ((length & 0xc0) == 0xc0) {
                if (at >= message_.size()) throw BadPacket{};
                const std::size_t target = (length & 0x3f) << 8 | message_[at++];
                if (!jumped) at_ = at;
                jumped = true;
                if (target >= limit) throw BadPacket{};
                at = limit = target;
                continue;
            }
            if (length & 0xc0) throw BadPacket{};
            if (!length) break;
            if (message_.size()-at < length) throw BadPacket{};
            if (!out.empty()) out.push_back('.');
            out.append(reinterpret_cast<const char*>(message_.data()+at),length);
            at += length;
            if (out.size() > 1024) throw BadPacket{};
        }
        if (!jumped) at_ = at;
        return out.empty() ? "." : out;
    }
private:
    void need(std::size_t n) const { if (message_.size()-at_ < n) throw BadPacket{}; }
    Bytes message_;
    std::size_t at_;
};

// The records of a message whose header counts are in host byte order.
std::vector<Record> parse(Bytes message, const std::array<Word,4>& counts) {
    Reader in(message,12);
    std::vector<Record> out;
    for (unsigned i = 0; i < counts[0]; ++i) { in.name(); in.integer(4); }
    for (unsigned section = 1; section < 4; ++section)
        for (unsigned i = 0; i < counts[section]; ++i) {
            Record r;
            r.name = in.name();
            r.type = Word(in.integer(2));
            in.integer(2); // class
            r.ttl = in.integer(4);
            const auto length = in.integer(2);
            const auto start = in.position();
            in.take(length);
            const auto end = in.position();
            in.seek(start);
            r.flags = section;
            const auto& l = layout(r.type);
            for (const auto field : l.fields) switch (field.kind) {
                case 'n': r.strings.push_back(in.name()); break;
                case 's': r.strings.push_back(in.string()); break;
                case '1': r.numbers.push_back(in.integer(1)); break;
                case '2': r.numbers.push_back(in.integer(2)); break;
                case '4': r.numbers.push_back(in.integer(4)); break;
                default: {
                    const auto bytes = in.take(field.kind == 'a' ? 4 : 16);
                    r.blob.assign(bytes.begin(),bytes.end());
                }
            }
            if (in.position() > end) throw BadPacket{};
            if (l.tail == 'T') while (in.position() < end) r.strings.push_back(in.string());
            else if (l.tail) {
                const auto bytes = in.take(end-in.position());
                r.blob.assign(bytes.begin(),bytes.end());
            }
            if (in.position() != end) throw BadPacket{};
            out.push_back(std::move(r));
        }
    return out;
}

unsigned unit(Charset charset) { return charset == Unicode ? 2 : 1; }

std::string read_text(Memory& m, Va address, Charset charset) {
    if (!address) return {};
    if (charset == Unicode) {
        std::u16string text;
        for (; text.size() < 65536; address += 2) {
            const auto c = m.read<char16_t>(address);
            if (!c) break;
            text.push_back(c);
        }
        return utf8(text);
    }
    std::string text;
    for (; text.size() < 65536; ++address) {
        const auto c = m.read<char>(address);
        if (!c) break;
        text.push_back(c);
    }
    return text;
}

std::vector<std::uint8_t> encode_text(const std::string& text, Charset charset) {
    std::vector<std::uint8_t> out;
    if (charset != Unicode) out.assign(text.begin(),text.end());
    else {
        std::u16string wide;
        // Labels may hold any byte; ill-formed UTF-8 is widened bytewise.
        try { wide = utf16(text); }
        catch (const FileError&) { for (unsigned char c : text) wide.push_back(c); }
        out.resize(wide.size()*2);
        std::memcpy(out.data(),wide.data(),out.size());
    }
    out.resize(out.size()+unit(charset));
    return out;
}

// One allocation per record holds the structure, its strings and its data,
// so freeing a record is one release.
constexpr Va data_offset = 32;
Va store(VirtualMemory& vm, Memory& m, const Record& r, Charset charset) {
    const auto& l = layout(r.type);
    const auto count = r.strings.size();
    unsigned fixed = l.size;
    if (l.tail == 'T') fixed += unsigned(8*count);
    else if (l.tail) fixed += unsigned(r.blob.size());
    std::vector<std::uint8_t> bytes((data_offset+std::max(fixed,40u)+7) & ~7u);
    std::vector<std::pair<std::size_t,std::size_t>> pointers; // field -> offset in the block
    unsigned text_bytes = 0;
    auto put = [&](std::size_t at, auto value) { std::memcpy(bytes.data()+at,&value,sizeof(value)); };
    auto text = [&](std::size_t field, const std::string& value) {
        const auto encoded = encode_text(value,charset);
        pointers.emplace_back(field,bytes.size());
        bytes.insert(bytes.end(),encoded.begin(),encoded.end());
        bytes.resize((bytes.size()+1) & ~std::size_t{1});
        return unsigned(encoded.size());
    };
    text(8,r.name);
    std::size_t number = 0, string = 0;
    for (const auto field : l.fields) {
        const auto at = data_offset+field.offset;
        switch (field.kind) {
        case 'n': case 's': text_bytes += text(at,r.strings.at(string++)); break;
        case '1': put(at,std::uint8_t(r.numbers.at(number++))); break;
        case '2': put(at,Word(r.numbers.at(number++))); break;
        case '4': put(at,r.numbers.at(number++)); break;
        default: std::memcpy(bytes.data()+at,r.blob.data(),r.blob.size());
        }
    }
    if (l.tail == 'T') {
        put(data_offset,Dword(count));
        for (std::size_t i = 0; i < count; ++i) text(data_offset+8+8*i,r.strings[i]);
    } else if (l.tail) {
        if (l.tail == 'R') put(data_offset+l.length_offset,Dword(r.blob.size()));
        else put(data_offset+l.length_offset,Word(r.blob.size()));
        if (!r.blob.empty()) std::memcpy(bytes.data()+data_offset+l.size,r.blob.data(),r.blob.size());
    }
    put(16,r.type);
    put(18,Word(fixed+text_bytes));
    put(20,(r.flags & ~0x18u) | charset << 3);
    put(24,r.ttl);
    const auto block = vm.allocate(bytes.size(),true);
    if (!block) throw std::bad_alloc();
    for (const auto [field,at] : pointers) put(field,block+at);
    m.write(block,bytes.data(),bytes.size());
    return block;
}

void release_list(VirtualMemory& vm, Memory& m, Va record) {
    while (record) {
        const auto next = m.read<Va>(record);
        vm.release(record);
        record = next;
    }
}

Va store_list(VirtualMemory& vm, Memory& m, const std::vector<Record>& records, Charset charset) {
    Va first = 0, last = 0;
    try {
        for (const auto& r : records) {
            const auto block = store(vm,m,r,charset);
            if (last) m.write(last,block);
            else first = block;
            last = block;
        }
    } catch (...) {
        release_list(vm,m,first);
        throw;
    }
    return first;
}

Charset charset_of(Dword flags) {
    const auto value = flags >> 3 & 3;
    return value ? Charset(value) : Unicode;
}

Record load_record(Memory& m, Va at, std::optional<Charset> forced = {}) {
    Record r;
    const auto flags = m.read<Dword>(at+20);
    const auto charset = forced ? *forced : charset_of(flags);
    r.name = read_text(m,m.read<Va>(at+8),charset);
    r.type = m.read<Word>(at+16);
    r.flags = flags & ~0x18u;
    r.ttl = m.read<Dword>(at+24);
    const auto& l = layout(r.type);
    auto bytes = [&](Va from, std::size_t n) { r.blob.resize(n); if (n) m.read(from,r.blob.data(),n); };
    for (const auto field : l.fields) {
        const auto from = at+data_offset+field.offset;
        switch (field.kind) {
        case 'n': case 's': r.strings.push_back(read_text(m,m.read<Va>(from),charset)); break;
        case '1': r.numbers.push_back(m.read<std::uint8_t>(from)); break;
        case '2': r.numbers.push_back(m.read<Word>(from)); break;
        case '4': r.numbers.push_back(m.read<Dword>(from)); break;
        default: bytes(from,field.kind == 'a' ? 4 : 16);
        }
    }
    const auto data = at+data_offset;
    if (l.tail == 'T') {
        const auto count = m.read<Dword>(data);
        if (count > 8192) throw BadPacket{};
        for (Dword i = 0; i < count; ++i) r.strings.push_back(read_text(m,m.read<Va>(data+8+8*i),charset));
    } else if (l.tail) {
        const std::size_t n = l.tail == 'R' ? m.read<Dword>(data+l.length_offset) : m.read<Word>(data+l.length_offset);
        if (n > 65536) throw BadPacket{};
        bytes(data+l.size,n);
    }
    return r;
}
std::vector<Record> load_list(Memory& m, Va record, std::optional<Charset> forced = {}) {
    std::vector<Record> out;
    for (; record; record = m.read<Va>(record)) {
        if (out.size() == 65536) throw BadPacket{};
        out.push_back(load_record(m,record,forced));
    }
    return out;
}

// DNS_NAME_FORMAT: domain, domain label, host name, host label, wildcard,
// SRV record, top-level domain.
unsigned validate(const std::string& name, unsigned format) {
    if (name.empty() || format > 6) return invalid_name;
    const bool label = format == 1 || format == 3;
    const bool root = format == 0 || format == 2;
    if (name == ".") return root ? 0 : invalid_name;
    if (format == 4 && name[0] != '*') return invalid_name;
    if (format == 5 && name[0] != '_') return invalid_name;
    if (label && name.find('.') != name.npos) return invalid_name;
    std::size_t start = 0;
    const auto text = name.ends_with('.') ? name.substr(0,name.size()-1) : name;
    if (text.empty() || text.size() > 253) return invalid_name;
    bool unusual = false, forbidden = false;
    for (unsigned index = 0; start <= text.size(); ++index) {
        auto end = text.find('.',start);
        if (end == text.npos) end = text.size();
        const auto part = std::string_view(text).substr(start,end-start);
        if (part.empty() || part.size() > 63) return invalid_name;
        if (!(format == 4 && !index && part == "*"))
            for (std::size_t i = 0; i < part.size(); ++i) {
                const auto c = static_cast<unsigned char>(part[i]);
                if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-') continue;
                // An SRV owner name starts its service labels with '_'.
                if (c == '_' && format == 5 && !i && part.size() > 1) continue;
                if (c == '_' || c >= 0x80) unusual = true;
                else forbidden = true;
            }
        start = end+1;
    }
    return forbidden ? invalid_name_char : unusual ? non_rfc_name : 0;
}

struct Answer { unsigned status; std::vector<Record> records; };

Answer query(const std::string& name, Word type, Network network) {
    Record r;
    r.name = name;
    r.type = type;
    r.ttl = 604800;
    r.flags = 0x2000;
    std::array<std::uint8_t,16> address{};
    // A literal address answers a query for its own type.
    if (inet_pton(AF_INET,name.c_str(),address.data()) == 1) {
        if (type != 1) return {no_records,{}};
        r.blob.assign(address.begin(),address.begin()+4);
        return {0,{r}};
    }
    if (inet_pton(AF_INET6,name.c_str(),address.data()) == 1) {
        if (type != 28) return {no_records,{}};
        r.blob.assign(address.begin(),address.end());
        return {0,{r}};
    }
    if (name.empty() || name.find(' ') != name.npos) return {invalid_name,{}};
    const auto host = trim_dots(name);
    if (host == "localhost" || host == lower(std::string(net::guest_host_name))) {
        std::vector<Record> records;
        if (type == 1 || type == 255) {
            r.type = 1;
            r.blob = {127,0,0,1};
            records.push_back(r);
        }
        if (network == Network::Host && host == "localhost" && (type == 28 || type == 255)) {
            r.type = 28;
            r.blob.assign(16,0);
            r.blob[15] = 1;
            records.push_back(r);
        }
        return records.empty() ? Answer{no_records,{}} : Answer{0,std::move(records)};
    }
    if (network == Network::Private) return {timed_out,{}};

    struct State {
        struct __res_state value{};
        State() { if (res_ninit(&value)) throw std::runtime_error("resolver"); }
        ~State() { res_ndestroy(&value); }
    } state;
    std::vector<std::uint8_t> buffer(65536);
    auto length = res_nquery(&state.value,name.c_str(),ns_c_in,type,buffer.data(),int(buffer.size()));
    if (length < 0) switch (state.value.res_h_errno) {
        case HOST_NOT_FOUND: return {name_error,{}};
        case NO_DATA: return {no_records,{}};
        case NO_RECOVERY: return {server_failure,{}};
        default: return {timed_out,{}};
    }
    length = std::min<int>(length,int(buffer.size()));
    if (length < 12) return {bad_packet,{}};
    std::array<Word,4> counts{};
    for (unsigned i = 0; i < 4; ++i) counts[i] = Word(buffer[4+2*i] << 8 | buffer[5+2*i]);
    try {
        auto records = parse(Bytes(buffer).first(std::size_t(length)),counts);
        std::erase_if(records,[](const Record& item) { return item.type == 41; }); // EDNS is transport data
        return records.empty() ? Answer{no_records,{}} : Answer{0,std::move(records)};
    } catch (const BadPacket&) { return {bad_packet,{}}; }
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::dns() {
    static constexpr auto charset = [](Context& x) {
        return x.name.ends_with("_W") ? Unicode : x.name.ends_with("_UTF8") ? Utf8 : Ansi;
    };
    static constexpr auto run_query = [](Context& x, Va name, Word type, Charset kind, Va output) -> unsigned {
        if (!name || !output) return invalid_parameter;
        x.m.write<Va>(output,0);
        auto answer = query(read_text(x.m,name,kind),type,x.r.options_.network);
        if (answer.status) return answer.status;
        try { x.m.write(output,store_list(x.r.vm_,x.m,answer.records,kind)); }
        catch (const std::bad_alloc&) { return no_memory; }
        return 0;
    };
    static constexpr Handler dns_query = [](Context& x) -> Va {
        // (name, type, options, extra, results, reserved)
        return run_query(x,x.arg(0),Word(x.arg(1)),charset(x),x.arg(4));
    };
    static constexpr Handler extract = [](Context& x) -> Va {
        // (message with a host-order header, length, results)
        const auto length = x.arg(1) & 0xffff;
        if (!x.arg(0) || length < 13 || !x.arg(2)) return invalid_parameter;
        std::vector<std::uint8_t> message(length);
        x.m.read(x.arg(0),message.data(),message.size());
        std::array<Word,4> counts{};
        std::memcpy(counts.data(),message.data()+4,8);
        try {
            auto records = parse(message,counts);
            if (records.empty() && (message[2] & 0x80)) return bad_packet; // a response without records
            x.m.write(x.arg(2),store_list(x.r.vm_,x.m,records,charset(x)));
            return 0;
        } catch (const BadPacket&) { return bad_packet; }
        catch (const std::bad_alloc&) { return no_memory; }
    };
    static constexpr Handler write_question = [](Context& x) -> Va {
        // (buffer, size in/out, name, type, id, recursion desired)
        if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return x.fail(invalid_parameter);
        const auto text = trim_dots(read_text(x.m,x.arg(2),charset(x)));
        std::vector<std::uint8_t> out(12);
        const Word id = Word(x.arg(4)), one = 1;
        std::memcpy(out.data(),&id,2);
        out[2] = x.arg32(5) ? 1 : 0; // RecursionDesired
        std::memcpy(out.data()+4,&one,2); // host order, as in every DNS_HEADER this API uses
        for (std::size_t start = 0; !text.empty() && start <= text.size();) {
            auto end = text.find('.',start);
            if (end == text.npos) end = text.size();
            if (end == start || end-start > 63) return x.fail(invalid_name);
            out.push_back(std::uint8_t(end-start));
            out.insert(out.end(),text.begin()+std::ptrdiff_t(start),text.begin()+std::ptrdiff_t(end));
            start = end+1;
        }
        out.push_back(0);
        out.push_back(std::uint8_t(x.arg(3) >> 8)); out.push_back(std::uint8_t(x.arg(3)));
        out.push_back(0); out.push_back(1); // IN
        const auto capacity = x.m.read<Dword>(x.arg(1));
        x.m.write(x.arg(1),Dword(out.size()));
        if (capacity < out.size()) return x.fail(122);
        x.m.write(x.arg(0),out.data(),out.size());
        return 1;
    };
    static constexpr Handler validate_name = [](Context& x) -> Va {
        return x.arg(0) ? validate(read_text(x.m,x.arg(0),charset(x)),x.arg32(1)) : invalid_name;
    };
    static constexpr Handler compare_names = [](Context& x) -> Va {
        if (!x.arg(0) || !x.arg(1)) return x.arg(0) == x.arg(1);
        const auto kind = charset(x);
        return trim_dots(read_text(x.m,x.arg(0),kind)) == trim_dots(read_text(x.m,x.arg(1),kind));
    };
    static constexpr Handler flush_entry = [](Context& x) { return Va{x.arg(0) != 0}; }; // nothing is cached
    static constexpr Handler free_list = [](Context& x) -> Va {
        // DNS_FREE_TYPE: flat, record list, parsed message fields.
        if (x.arg32(1) == 1) release_list(x.r.vm_,x.m,x.arg(0));
        else x.r.vm_.release(x.arg(0));
        return 0;
    };
    static constexpr auto copy = [](Context& x, bool set) -> Va {
        // (record, input character set, output character set)
        if (!x.arg(0)) return 0;
        const auto from = Charset(x.arg32(1) & 3), to = Charset(x.arg32(2) & 3);
        const auto in = from ? std::optional<Charset>(from) : std::nullopt;
        try {
            const auto out = to ? to : charset_of(x.m.read<Dword>(x.arg(0)+20));
            return set ? store_list(x.r.vm_,x.m,load_list(x.m,x.arg(0),in),out)
                       : store(x.r.vm_,x.m,load_record(x.m,x.arg(0),in),out);
        } catch (const BadPacket&) { return x.fail(13); }
        catch (const std::bad_alloc&) { return x.fail(no_memory); }
    };

    static constexpr Entry entries[]{
        {D,"DnsQuery_W",dns_query},{D,"DnsQuery_A",dns_query},{D,"DnsQuery_UTF8",dns_query},
        {D,"DnsQueryEx",[](Context& x) -> Va {
            // DNS_QUERY_REQUEST and DNS_QUERY_RESULT, versions 1 to 3.
            const auto request = x.arg(0), result = x.arg(1);
            if (!request || !result) return invalid_parameter;
            const auto version = x.m.read<Dword>(request);
            if (!version || version > 3) return invalid_parameter;
            const auto status = run_query(x,x.m.read<Va>(request+8),x.m.read<Word>(request+16),Unicode,result+16);
            x.m.write(result+4,status);
            x.m.write(result+8,x.m.read<Va>(request+24));
            return status;
        }},
        {D,"DnsCancelQuery",[](Context&) { return Va{invalid_parameter}; }}, // no query is ever pending
        {D,"DnsFree",free_list},{D,"DnsRecordListFree",free_list},
        {D,"DnsExtractRecordsFromMessage_W",extract},{D,"DnsExtractRecordsFromMessage_UTF8",extract},
        {D,"DnsWriteQuestionToBuffer_W",write_question},{D,"DnsWriteQuestionToBuffer_UTF8",write_question},
        {D,"DnsValidateName_W",validate_name},{D,"DnsValidateName_A",validate_name},
        {D,"DnsValidateName_UTF8",validate_name},
        {D,"DnsNameCompare_W",compare_names},{D,"DnsNameCompare_A",compare_names},
        {D,"DnsFlushResolverCache",[](Context&) { return Va{1}; }},
        {D,"DnsFlushResolverCacheEntry_A",flush_entry},{D,"DnsFlushResolverCacheEntry_W",flush_entry},
        {D,"DnsFlushResolverCacheEntry_UTF8",flush_entry},
        {D,"DnsGetCacheDataTable",[](Context& x) -> Va {
            // The runtime keeps no resolver cache, so the table is empty.
            if (!x.arg(0)) return 0;
            x.m.write<Va>(x.arg(0),0);
            return 1;
        }},
        {D,"DnsRecordCompare",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return 0;
            // A record without a character set takes the native (Unicode) one
            // for the whole comparison.
            const bool plain = !(x.m.read<Dword>(x.arg(0)+20) >> 3 & 3);
            const auto forced = plain ? std::optional<Charset>(Unicode) : std::nullopt;
            return same_data(load_record(x.m,x.arg(0),forced),load_record(x.m,x.arg(1),forced));
        }},
        {D,"DnsRecordSetCompare",[](Context& x) -> Va {
            // (set 1, set 2, only in 1, only in 2)
            const auto a = load_list(x.m,x.arg(0)), b = load_list(x.m,x.arg(1));
            auto only = [](const auto& from, const auto& other) {
                std::vector<Record> out;
                for (const auto& r : from)
                    if (std::ranges::none_of(other,[&](const auto& o) { return same_data(r,o); })) out.push_back(r);
                return out;
            };
            const auto first = only(a,b), second = only(b,a);
            if (x.arg(2)) x.m.write(x.arg(2),store_list(x.r.vm_,x.m,first,Unicode));
            if (x.arg(3)) x.m.write(x.arg(3),store_list(x.r.vm_,x.m,second,Unicode));
            return !a.empty() && !b.empty() && first.empty() && second.empty();
        }},
        {D,"DnsRecordCopyEx",[](Context& x) { return copy(x,false); }},
        {D,"DnsRecordSetCopyEx",[](Context& x) { return copy(x,true); }},
        {D,"DnsRecordSetDetach",[](Context& x) -> Va {
            // Removes and returns the last record of the list.
            Va prior = 0, last = x.arg(0);
            if (!last) return 0;
            while (const auto next = x.m.read<Va>(last)) { prior = last; last = next; }
            if (prior) x.m.write<Va>(prior,0);
            return last;
        }},
        {D,"DnsQueryConfig",[](Context& x) -> Va {
            // (configuration, flags, adapter, reserved, buffer, size in/out)
            if (!x.arg(5)) return invalid_parameter;
            const auto kind = x.arg32(0);
            std::vector<std::uint8_t> value;
            if (kind < 3 || (kind >= 12 && kind < 18)) {
                // Primary domain name (none), host name and full host name,
                // each as UTF-16, ANSI and UTF-8.
                value = encode_text(kind < 3 ? "" : std::string(net::guest_host_name),kind % 3 ? Utf8 : Unicode);
            } else if (kind == 6) {
                if (x.r.options_.network == Network::Private) return no_dns_servers;
                struct __res_state state{};
                if (res_ninit(&state)) return no_dns_servers;
                std::vector<Dword> list{0};
                for (int i = 0; i < state.nscount; ++i)
                    if (state.nsaddr_list[i].sin_family == AF_INET) list.push_back(state.nsaddr_list[i].sin_addr.s_addr);
                res_ndestroy(&state);
                if (list.size() == 1) return no_dns_servers;
                list[0] = Dword(list.size()-1);
                value.resize(list.size()*4);
                std::memcpy(value.data(),list.data(),value.size());
            } else return invalid_parameter;
            const auto capacity = x.m.read<Dword>(x.arg(5));
            x.m.write(x.arg(5),Dword(value.size()));
            if (!x.arg(4)) return 0;
            if (x.arg32(1) & 1) { // DNS_CONFIG_FLAG_ALLOC
                const auto block = x.r.vm_.allocate(value.size());
                if (!block) return no_memory;
                x.m.write(block,value.data(),value.size());
                x.m.write(x.arg(4),block);
                return 0;
            }
            if (capacity < value.size()) return more_data;
            x.m.write(x.arg(4),value.data(),value.size());
            return 0;
        }},
    };
    return entries;
}

} // namespace transmute::win64
