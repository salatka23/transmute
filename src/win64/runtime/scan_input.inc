// Shared by the string and FILE front ends in streams.cpp. Only exact entry
// points are advertised. system_exports.cpp restricts common calls to UCRT.
enum class ScanSource { string, counted, file, standard };

struct ScanEntry {
    std::string_view name;
    ScanSource source;
    bool wide{};
    bool buffer() const { return source == ScanSource::string || source == ScanSource::counted; }
    bool common() const { return name.starts_with("__stdio_common_"); }
};

const ScanEntry* scan_entry(std::string_view name) {
    if (name.find("scanf") == name.npos) return nullptr;
    using enum ScanSource;
    static constexpr ScanEntry names[]{
        {"sscanf",string}, {"sscanf_s",string}, {"vsscanf",string}, {"vsscanf_s",string},
        {"swscanf",string,true}, {"swscanf_s",string,true}, {"vswscanf",string,true}, {"vswscanf_s",string,true},
        {"_sscanf_l",string}, {"_sscanf_s_l",string}, {"_swscanf_l",string,true}, {"_swscanf_s_l",string,true},
        {"_snscanf",counted}, {"_snscanf_s",counted}, {"_snscanf_l",counted}, {"_snscanf_s_l",counted},
        {"_snwscanf",counted,true}, {"_snwscanf_s",counted,true},
        {"_snwscanf_l",counted,true}, {"_snwscanf_s_l",counted,true},
        {"fscanf",file}, {"fscanf_s",file}, {"vfscanf",file}, {"vfscanf_s",file},
        {"fwscanf",file,true}, {"fwscanf_s",file,true}, {"vfwscanf",file,true}, {"vfwscanf_s",file,true},
        {"_fscanf_l",file}, {"_fscanf_s_l",file}, {"_fwscanf_l",file,true}, {"_fwscanf_s_l",file,true},
        {"scanf",standard}, {"scanf_s",standard}, {"vscanf",standard}, {"vscanf_s",standard},
        {"wscanf",standard,true}, {"wscanf_s",standard,true}, {"vwscanf",standard,true}, {"vwscanf_s",standard,true},
        {"_scanf_l",standard}, {"_scanf_s_l",standard}, {"_wscanf_l",standard,true}, {"_wscanf_s_l",standard,true},
        {"__stdio_common_vsscanf",counted}, {"__stdio_common_vswscanf",counted,true},
        {"__stdio_common_vfscanf",file}, {"__stdio_common_vfwscanf",file,true}
    };
    for (const auto& entry : names) if (entry.name == name) return &entry;
    return nullptr;
}

namespace scan {

bool space(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
int lower(int c) { return c >= 'A' && c <= 'Z' ? c + ('a'-'A') : c; }
unsigned digit(int c) {
    if (c >= '0' && c <= '9') return c-'0';
    if (lower(c) >= 'a' && lower(c) <= 'f') return lower(c)-'a'+10;
    return 16;
}

// A guest va_list is an address of eight-byte home/stack slots. Direct
// calls instead use Call::arg, including RCX, RDX, R8 and R9 where applicable.
// Argument order is independent of the number of assignments (%n, sizes).
struct Arguments {
    Call& call;
    unsigned first;
    bool indirect;
    unsigned used{};

    Va next() {
        const auto index = used++;
        if (!indirect) return call.arg(first+index);
        const auto base = call.arg(first);
        const auto offset = sizeof(Va)*static_cast<Va>(index);
        if (!base || base > UINT64_MAX-offset-(sizeof(Va)-1))
            throw FileError(998,"invalid scanf va_list");
        return call.memory.read<Va>(base+offset);
    }

    Va destination() {
        const auto dest = next();
        if (!dest) throw FileError(87,"null scanf destination");
        return dest;
    }
};

// The virtual ANSI code page is UTF-8. Validate each sequence using the
// same strict conversion as the file and formatted-output services.
template<class ReadByte>
std::u16string decode(int lead, ReadByte continuation) {
    if (lead < 0xc2 || lead > 0xf4) throw FileError(1113,"invalid scanf lead byte");
    const unsigned size = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    char bytes[4]{static_cast<char>(lead)};
    for (unsigned i=1; i<size; ++i) {
        const int c = continuation(i);
        if (c < 0x80 || c > 0xbf) throw FileError(1113,"invalid scanf continuation");
        bytes[i] = static_cast<char>(c);
    }
    return utf16({bytes,size});
}

// A string ends at its first NUL or the caller's count, whichever comes
// first. A file can contain a literal NUL. Peek only the next required unit,
// so an exact-width field needs no readable byte beyond its end.
struct Input {
    Memory& memory;
    Stream* stream;
    bool wide;
    Va base, limit;
    Va consumed{};
    int cached{-2};
    unsigned bytes{};
    char16_t tail{};

    int read() {
        if (!stream) {
            if (consumed >= limit) return -1;
            const Va step = wide ? 2 : 1;
            if (base > UINT64_MAX-consumed*step-(step-1)) throw FileError(998,"invalid scanf source");
            const auto address = base+consumed*step;
            const int c = wide ? memory.read<std::uint16_t>(address) : memory.read<std::uint8_t>(address);
            return c ? c : -1;
        }
        bytes = 0;
        tail = 0;
        if (wide && stream->wide_tail) return stream->wide_tail;
        const int first = stream->peek();
        if (first < 0) return -1;
        bytes = 1;
        if (!wide) return first;
        if (!stream->text) {
            const int second = stream->peek_byte(1);
            if (second < 0) throw FileError(1113,"partial UTF-16 input");
            bytes = 2;
            return first | (second << 8);
        }
        if (first < 0x80) return first;
        const auto units = decode(first,[&](unsigned i) {
            ++bytes;
            return stream->peek_byte(i);
        });
        if (units.size() == 2) tail = units[1];
        return units[0];
    }

    int peek() {
        if (cached == -2) cached = read();
        return cached;
    }

    int take() {
        const int c = peek();
        if (c < 0) return c;
        if (consumed >= (1u << 24)) throw FileError(122,"excessive scanf input");
        if (stream) {
            for (unsigned i=0; i<bytes; ++i) stream->get();
            stream->wide_tail = tail;
        }
        cached = -2;
        ++consumed;
        return c;
    }

    void skip() { while (space(peek())) take(); }
};

struct ScanSet {
    bool invert{};
    std::vector<std::pair<int,int>> ranges;

    void parse(std::u16string_view& fmt) {
        invert = fmt.starts_with('^');
        if (invert) fmt.remove_prefix(1);
        // A leading ']' is data. '-' at either end is literal. Windows
        // recognizes reversed ranges such as [z-a] as well as [a-z].
        while (!fmt.empty()) {
            int from = fmt.front();
            fmt.remove_prefix(1);
            if (from == ']' && !ranges.empty()) {
                std::sort(ranges.begin(),ranges.end());
                for (std::size_t i=1; i<ranges.size(); ++i)
                    ranges[i].second = std::max(ranges[i].second,ranges[i-1].second);
                return;
            }
            int to = from;
            if (fmt.size() >= 2 && fmt[0] == '-' && fmt[1] != ']') {
                to = fmt[1];
                fmt.remove_prefix(2);
            }
            ranges.emplace_back(std::min(from,to),std::max(from,to));
        }
        throw FileError(87,"unterminated scanf set");
    }

    bool contains(int c) const {
        // Each endpoint includes all earlier overlapping or nested ranges.
        auto after = std::upper_bound(ranges.begin(),ranges.end(),std::pair{c,INT_MAX});
        return invert != (after != ranges.begin() && (after-1)->second >= c);
    }
};

enum class Length { normal, byte, half, word, long_word, quad, real, wide };
struct Spec {
    bool suppress{}, characters{}, exact{}, floating{}, output_wide{}, literal{};
    unsigned width{}, bytes{};
    char16_t type{};
    ScanSet set;

    Spec(std::u16string_view& fmt, bool windows_wide, bool legacy) {
        auto eat = [&](std::u16string_view prefix) {
            if (!fmt.starts_with(prefix)) return false;
            fmt.remove_prefix(prefix.size());
            return true;
        };
        suppress = eat(u"*");
        const auto before = fmt.size();
        const bool early_short = legacy && !fmt.starts_with(u"hh") && eat(u"h"); // msvcrt.dll takes the width and the size in any order
        while (!fmt.empty() && digit(fmt.front()) < 10) {
            width = width*10 + digit(fmt.front());
            if (width > max_field) throw FileError(87,"excessive scanf width");
            fmt.remove_prefix(1);
        }
        if (legacy) while (fmt.starts_with('0')) fmt.remove_prefix(1);
        if (!width && !legacy && before != fmt.size()) throw FileError(87,"zero scanf width");

        Length size = Length::normal;
        if (legacy && eat(u"hh")) size = Length::normal; // the second h undoes the first
        else if (early_short) size = Length::half;
        else if (eat(u"hh")) size = Length::byte;
        else if (eat(u"h")) size = Length::half;
        else if (eat(u"ll") || eat(u"I64") || eat(u"j") || eat(u"z") || eat(u"t")) size = Length::quad;
        else if (eat(u"l")) size = Length::long_word;
        else if (eat(u"I32")) size = Length::word;
        else if (eat(u"I")) size = Length::quad;
        else if (eat(u"L")) size = Length::real;
        else if (eat(u"w")) size = Length::wide;
        if (legacy && size == Length::half && !fmt.empty() && digit(fmt.front()) < 10) {
            width = 0;
            while (!fmt.empty() && digit(fmt.front()) < 10) {
                width = std::min(width*10+digit(fmt.front()),unsigned(max_field));
                fmt.remove_prefix(1);
            }
        }
        if (fmt.empty()) throw FileError(87,"incomplete scanf conversion");
        type = fmt.front();
        fmt.remove_prefix(1);
        if (legacy && std::u16string_view(u"aAeEfFgGcCsS[diuoxXpn").find(type) == fmt.npos) {
            literal = true; // any other character only matches itself
            return;
        }
        exact = type == 'c' || type == 'C';
        characters = exact || type == 's' || type == 'S' || type == '[';
        floating = std::u16string_view(u"aAeEfFgG").find(type) != fmt.npos;
        if (characters) {
            if (size == Length::half) output_wide = false;
            else if (size == Length::long_word || size == Length::wide || size == Length::real) output_wide = true;
            else if (size == Length::normal) output_wide = windows_wide != (type == 'C' || type == 'S');
            else throw FileError(87,"invalid scanf character size");
            if (type == '[') set.parse(fmt);
        } else if (floating) {
            if (size != Length::normal && size != Length::long_word && size != Length::real)
                throw FileError(87,"invalid scanf floating size");
            bytes = size == Length::normal ? 4 : 8;
        } else {
            if (std::u16string_view(u"diuoxXpn").find(type) == fmt.npos ||
                size == Length::wide || size == Length::real || (type == 'p' && size != Length::normal))
                throw FileError(87,"invalid scanf conversion");
            // Win64 is LLP64. The l modifier still means a four-byte long.
            bytes = type == 'p' || size == Length::quad ? 8 :
                    size == Length::byte ? 1 : size == Length::half ? 2 : 4;
        }
        if (!width) width = exact ? 1 : UINT_MAX;
    }
};

// Bound every numeric lookahead by the field width, including prefixes,
// signs, decimal points and exponents. A delimiter stays with the source.
struct Field {
    Input& input;
    unsigned width, used{};
    int peek() { return used < width ? input.peek() : -1; }
    int take() {
        if (used == max_field) throw FileError(122,"excessive scanf numeric field");
        ++used;
        return input.take();
    }
};

bool integer(Field field, const Spec& spec, Arguments& args, unsigned& error) {
    const bool pointer = spec.type == 'p';
    const bool negative = field.peek() == '-';
    if (negative || field.peek() == '+') field.take();
    unsigned base = spec.type == 'i' ? 0 : spec.type == 'o' ? 8 :
                    spec.type == 'x' || spec.type == 'X' || pointer ? 16 : 10;
    unsigned digits = 0;
    if ((!base || base == 16) && field.peek() == '0') {
        field.take();
        if (lower(field.peek()) == 'x') {
            field.take();
            base = 16;
        } else {
            ++digits;
            if (!base) base = 8;
        }
    }
    if (!base) base = 10;
    const bool sign = spec.type == 'd' || spec.type == 'i';
    const Va bound = sign ? Va{INT64_MAX}+negative : UINT64_MAX;
    const auto cutoff = bound/base, last = bound%base;
    Va value = 0;
    bool overflow = false;
    while (!pointer || digits < 16) {
        const auto d = digit(field.peek());
        if (d >= base) break;
        field.take();
        ++digits;
        if (value > cutoff || (value == cutoff && d > last)) overflow = true;
        if (!overflow) value = value*base+d;
    }
    if (!digits) return false;
    if (!spec.suppress) {
        if (overflow) { error = 34; value = bound; }
        if (negative && (!overflow || sign)) value = -value;
        // Both guest and host are little-endian. Store only the indicated
        // low bytes in a single checked transaction, even across a page.
        args.call.memory.write(args.destination(),&value,spec.bytes);
    }
    return true;
}

bool floating(Field field, const Spec& spec, Arguments& args, unsigned& error) {
    std::string text;
    auto take = [&] { text.push_back(static_cast<char>(field.take())); };
    auto sign = [&] { if (field.peek() == '+' || field.peek() == '-') take(); };
    auto match = [&](std::string_view word) {
        for (char c : word) {
            if (lower(field.peek()) != c) return false;
            take();
        }
        return true;
    };
    sign();
    if (lower(field.peek()) == 'i') {
        if (!match("inf") || (lower(field.peek()) == 'i' && !match("inity"))) return false;
    } else if (lower(field.peek()) == 'n') {
        if (!match("nan")) return false;
        if (field.peek() == '(') {
            take();
            while ((lower(field.peek()) >= 'a' && lower(field.peek()) <= 'z') ||
                   digit(field.peek()) < 10 || field.peek() == '_') take();
            if (field.peek() != ')') return false;
            take();
        }
    } else {
        unsigned base = 10;
        bool digits = false;
        if (field.peek() == '0') {
            take();
            if (lower(field.peek()) == 'x') { take(); base = 16; }
            else digits = true;
        }
        auto sequence = [&] {
            while (digit(field.peek()) < base) { take(); digits = true; }
        };
        sequence();
        if (field.peek() == '.') { take(); sequence(); }
        if (!digits) return false;
        if (lower(field.peek()) == (base == 16 ? 'p' : 'e')) {
            take();
            sign();
            if (digit(field.peek()) >= 10) return false;
            while (digit(field.peek()) < 10) take();
        }
    }
    if (spec.suppress) return true;
    auto store = [&](auto parsed) {
        if (parsed.consumed != text.size()) return false;
        args.call.memory.write(args.destination(),parsed.value);
        if (parsed.out_of_range) error = 34;
        return true;
    };
    // These are non-variadic C-locale parsers of an owned numeric token.
    // Parse binary32 directly, avoiding a double rounding via binary64.
    return spec.bytes == 4 ? store(host::parse_float(text.c_str())) : store(host::parse_double(text.c_str()));
}

enum class Match { success, mismatch, end };

Match characters(Input& input, const Spec& spec, Arguments& args, bool secure, unsigned& error) {
    std::string bytes;
    std::u16string words;
    unsigned count = 0;
    while (count < spec.width) {
        const int c = input.peek();
        if (c < 0 || (spec.type == '[' ? !spec.set.contains(c) : !spec.exact && space(c))) break;
        if (count == max_field) throw FileError(122,"excessive scanf character field");
        input.take();
        if (!input.wide && spec.output_wide && c >= 0x80) {
            const auto units = decode(c,[&](unsigned) { return input.take(); });
            if (units.size() > spec.width-count) throw FileError(1113,"split scanf surrogate pair");
            if (units.size() > max_field-count) throw FileError(122,"excessive scanf character field");
            count += units.size();
            if (!spec.suppress) words += units;
        } else {
            ++count;
            if (spec.suppress) continue;
            if (input.wide || spec.output_wide) words.push_back(static_cast<char16_t>(c));
            else bytes.push_back(static_cast<char>(c));
        }
    }
    if (spec.exact && count != spec.width) return Match::end;
    if (!count) return Match::mismatch;
    if (spec.suppress) return Match::success;

    const auto address = args.destination();
    if (input.wide && !spec.output_wide) bytes = utf8(words);
    const auto units = (spec.output_wide ? words.size() : bytes.size()) + !spec.exact;
    if (secure) {
        // Each size is an unsigned int occupying its own Win64 slot.
        const auto capacity = static_cast<unsigned>(args.next());
        if (!capacity) throw FileError(87,"zero scanf buffer capacity");
        if (units > capacity) {
            // What fits is stored, and then the first element is cleared.
            if (spec.output_wide) {
                words.resize(capacity);
                words[0] = 0;
                args.call.memory.write(address,words.data(),capacity*sizeof(char16_t));
            } else {
                bytes.resize(capacity);
                bytes[0] = 0;
                args.call.memory.write(address,bytes.data(),capacity);
            }
            error = 34;
            return Match::mismatch;
        }
    }
    // Include a string terminator in the same checked store as the data.
    // %c writes exactly the requested characters, without a terminator.
    if (spec.output_wide) args.call.memory.write(address,words.c_str(),units*sizeof(char16_t));
    else args.call.memory.write(address,bytes.c_str(),units);
    return Match::success;
}

std::u16string format(Call& c, Va address, bool wide) {
    if (!address) throw FileError(87,"null scanf format");
    try {
        if (wide) return c.wide(address);
        // Keep narrow literals and scansets byte-oriented, including bytes
        // above 127. Do not interpret the guest format as a host format.
        std::u16string result;
        for (unsigned char ch : c.narrow(address)) result.push_back(ch);
        return result;
    } catch (const MemoryFault&) { throw; }
      catch (const std::runtime_error&) { throw FileError(87,"unterminated scanf format"); }
}

Va execute(Call& c, const ScanEntry& entry, Stream* stream, unsigned& assigned, unsigned& error) {
    // Common vsscanf takes (options, source, count, format, locale, args).
    // Common vfscanf omits count. Locale-specific aliases accept NULL to
    // request the default locale, as in the other CRT formatting services.
    // Every supported locale scans numbers like the C locale. The msvcrt
    // compatibility option (4) changes nothing that is defined here.
    constexpr Va secure_flag = 1, legacy_wide = 2, legacy_msvcrt = 4;
    const bool common = entry.common();
    const bool counted = entry.source == ScanSource::counted;
    const bool locale = common || entry.name.ends_with("_l");
    const unsigned index = (entry.source != ScanSource::standard) + unsigned(common) + unsigned(counted);
    const Va flags = common ? c.arg(0) : legacy_wide;
    if (flags & ~(secure_flag | legacy_wide | legacy_msvcrt)) throw FileError(87,"unsupported scanf options");
    const bool secure = (flags & secure_flag) || entry.name.ends_with("_s") || entry.name.ends_with("_s_l");
    const auto source = entry.buffer() ? c.arg(common ? 1 : 0) : 0;
    const auto limit = counted ? c.arg(index-1) : UINT64_MAX;
    if (entry.buffer() && (!source || (!limit && !common))) throw FileError(87,"invalid scanf input");
    Input input{c.memory,stream,entry.wide,source,limit};
    Arguments args{c,index+1+locale,common || entry.name.starts_with('v')};
    const auto pattern = format(c,c.arg(index),entry.wide);
    std::u16string_view fmt(pattern);
    auto end = [&]() -> Va { return assigned ? assigned : failed; };
    while (!fmt.empty()) {
        const auto ch = fmt.front();
        fmt.remove_prefix(1);
        if (space(ch)) {
            input.skip();
            continue;
        }
        if (ch != '%' || fmt.starts_with('%')) {
            if (ch == '%') fmt.remove_prefix(1);
            if (input.peek() < 0) return end();
            if (input.peek() != ch) break;
            input.take();
            continue;
        }
        const Spec spec(fmt,entry.wide && (flags & legacy_wide),c.legacy_crt);
        if (spec.literal) {
            if (input.peek() < 0) return end();
            if (input.peek() != spec.type) break;
            input.take();
            continue;
        }
        if (spec.type == 'n') {
            if (!spec.suppress) c.memory.write(args.destination(),&input.consumed,spec.bytes);
            continue;
        }
        if (!spec.exact && spec.type != '[') input.skip();
        if (input.peek() < 0) return end();
        if (spec.characters) {
            const auto matched = characters(input,spec,args,secure,error);
            if (matched == Match::end) return end();
            if (matched == Match::mismatch) break;
        } else {
            Field field{input,spec.width};
            if (!(spec.floating ? floating(field,spec,args,error) : integer(field,spec,args,error))) {
                if (input.peek() < 0) return end(); // the field was cut short
                break;
            }
        }
        if (!spec.suppress) ++assigned;
    }
    return assigned;
}

} // namespace scan

Va scan_input(Call& c, const ScanEntry& entry, Stream* stream, Va cell) {
    unsigned assigned = 0, error = 0;
    Va result = failed;
    try {
        result = scan::execute(c,entry,stream,assigned,error);
    } catch (const MemoryFault&) { error = 14; }
      catch (const std::out_of_range&) { error = 22; }
      catch (const std::bad_alloc&) { error = 12; }
      catch (const FileError& e) {
        error = crt_error(e.code);
        if (stream && e.code != 87 && e.code != 998 && e.code != 122) {
            stream->failure = true;
            c.memory.write(cell+4,e.code);
        }
    }
    // A buffered FILE owns its read-ahead. For unbuffered disk input,
    // return any unmatched bytes to the underlying descriptor as well.
    if (stream && stream->file && !stream->capacity && stream->queued) stream->flush();
    if (error) c.memory.write(cell,error);
    // Keep earlier successful writes and their count on a subsequent fault.
    return assigned ? assigned : result;
}
