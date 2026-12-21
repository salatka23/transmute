// Encodings are managed objects. The framework getters are singletons and
// newly constructed codecs own their preamble and error handling policy.
    static bool encoding_class(std::string_view type) {
        return type == "System.Text.Encoding" || type == "System.Text.UTF8Encoding" ||
               type == "System.Text.UnicodeEncoding" || type == "System.Text.UTF32Encoding" ||
               type == "System.Text.ASCIIEncoding";
    }
    static bool encoding_matches(Codec codec, std::string_view type) {
        if (type == "System.Text.Encoding") return true;
        if (codec == Codec::Ascii) return type == "System.Text.ASCIIEncoding";
        if (codec == Codec::Utf8) return type == "System.Text.UTF8Encoding";
        if (codec == Codec::Utf16LE || codec == Codec::Utf16BE) return type == "System.Text.UnicodeEncoding";
        return type == "System.Text.UTF32Encoding";
    }
    EncodingInfo encoding_info(Value value) {
        if (value == Value::ref()) fault("System.ArgumentNullException","null encoding");
        return object(value,Item::Encoding).encoding;
    }
    static std::string preamble(EncodingInfo info) {
        return info.preamble ? encode_text(u"\ufeff",info.codec) : std::string{};
    }
    static BadText fallback(EncodingInfo info) {
        return info.strict ? BadText::Fallback : BadText::Replace;
    }
    Value framework_encoding(Codec codec) {
        auto [it,inserted] = encodings_.try_emplace(codec);
        if (inserted) {
            it->second = allocate(Item::Encoding);
            object(it->second).encoding = {codec,codec != Codec::Ascii,false};
        }
        return it->second;
    }
    static constexpr struct CodePage {
        Codec codec;
        Word id;
        View web;
    } code_pages[] = {
        {Codec::Ascii,20127,u"us-ascii"}, {Codec::Utf8,65001,u"utf-8"},
        {Codec::Utf16LE,1200,u"utf-16"}, {Codec::Utf16BE,1201,u"utf-16BE"},
        {Codec::Utf32LE,12000,u"utf-32"}, {Codec::Utf32BE,12001,u"utf-32BE"}
    };
    Value encoding_factory(const Method& m, std::span<const Value> args) {
        if (args.empty()) {
            if (m.name == "get_UTF8") return framework_encoding(Codec::Utf8);
            if (m.name == "get_ASCII") return framework_encoding(Codec::Ascii);
            if (m.name == "get_Unicode") return framework_encoding(Codec::Utf16LE);
            if (m.name == "get_BigEndianUnicode") return framework_encoding(Codec::Utf16BE);
            if (m.name == "get_UTF32") return framework_encoding(Codec::Utf32LE);
        }
        if (m.name == "GetEncoding" && args.size() == 1) {
            if (m.signature.args[0].kind == I4) {
                const auto code = args[0].integer();
                if (code < 0 || code > 65535) fault("System.ArgumentOutOfRangeException","invalid code page");
                for (auto page : code_pages) if (code == page.id) return framework_encoding(page.codec);
                fail("unsupported managed code page");
            }
            const auto name = mapped_case(string_view(args[0]),false);
            for (auto page : code_pages) if (name == mapped_case(page.web,false)) return framework_encoding(page.codec);
            if (name == u"ascii") return framework_encoding(Codec::Ascii);
            if (name == u"unicode") return framework_encoding(Codec::Utf16LE);
            if (name == u"unicodefffe") return framework_encoding(Codec::Utf16BE);
            fault("System.ArgumentException","unknown encoding name");
        }
        if (m.name == "Convert" && (args.size() == 3 || args.size() == 5)) {
            const auto src = encoding_info(args[0]), dst = encoding_info(args[1]);
            const auto data = byte_data(args[2]);
            const auto part = encoding_slice(Bytes(data),args.subspan(3));
            const auto chars = decode_text(part,src.codec,fallback(src));
            return byte_array(byte_view(encode_text(chars,dst.codec,fallback(dst))));
        }
        fail("unsupported System.Text.Encoding member " + m.name);
    }
    template<class Span>
    static Span encoding_slice(Span data, std::span<const Value> range) {
        if (range.empty()) return data;
        if (range.size() < 2) fail("invalid encoding range");
        const auto start = nonnegative(range[0]), count = nonnegative(range[1]);
        if (start > data.size() || count > data.size()-start)
            fault("System.ArgumentOutOfRangeException","encoding range exceeds source length");
        return Span(data.begin()+start,count);
    }
    template<class Span>
    Value encoding_output(Span data, Byte kind, Codec codec, std::span<const Value> destination) {
        const auto start = destination.empty() ? 0 : nonnegative(destination[1]);
        const auto output = destination.empty() ? sequence(data.size(),{kind}) : destination[0];
        auto& target = require_array(output);
        if (target.content.kind != kind) fail("invalid encoding destination");
        if (start > target.length()) fault("System.ArgumentOutOfRangeException","invalid destination offset");
        auto count = std::min<std::size_t>(data.size(),target.length()-start);
        if (count < data.size()) {
            // The encoders commit a prefix before throwing on short
            // output, except the ASCII fast path which preflights it.
            if (codec == Codec::Ascii) count = 0;
            else if constexpr (sizeof(typename Span::value_type) == 2) {
                if (codec != Codec::Utf8 && count && data[count] >= 0xdc00 && data[count] <= 0xdfff) --count;
            } else if (codec == Codec::Utf8) {
                while (count && (data[count] & 0xc0) == 0x80) --count;
            } else if (codec == Codec::Utf32LE || codec == Codec::Utf32BE) count -= count%4;
            else {
                count -= count%2;
                const auto top = data[count+(codec == Codec::Utf16LE)];
                if (count && top >= 0xdc && top <= 0xdf) count -= 2;
            }
        }
        if (target.packed) std::copy_n(data.begin(),count,target.packed->begin()+start);
        else for (std::size_t i = 0; i < count; ++i) target.elements[start+i] = Value::i4(data[i]);
        if (count < data.size()) fault("System.ArgumentException","encoding destination too small");
        return destination.empty() ? output : Value::i4(data.size());
    }
    Value encoding_api(const Method& m, std::span<const Value> args) {
        const auto& name = m.name;
        if (!m.signature.instance) return encoding_factory(m,args);
        if (args.empty()) fail("missing encoding receiver");
        auto& config = object(args[0],Item::Encoding).encoding;
        if (name == ".ctor") {
            if (m.type == "System.Text.UTF8Encoding" && args.size() <= 3)
                config = {Codec::Utf8,args.size() >= 2 && args[1].integer(),args.size() == 3 && args[2].integer()};
            else if (m.type == "System.Text.ASCIIEncoding" && args.size() == 1) config = {Codec::Ascii};
            else if ((m.type == "System.Text.UnicodeEncoding" || m.type == "System.Text.UTF32Encoding") &&
                     (args.size() == 1 || args.size() == 3 || args.size() == 4)) {
                const bool big = args.size() >= 3 && args[1].integer();
                const bool wide = m.type == "System.Text.UTF32Encoding";
                config = {wide ? (big ? Codec::Utf32BE : Codec::Utf32LE) : (big ? Codec::Utf16BE : Codec::Utf16LE),
                          args.size() < 3 || args[2].integer(), args.size() == 4 && args[3].integer()};
            } else fail("unsupported text encoding constructor");
            return {};
        }
        if (!encoding_matches(config.codec,m.type)) fail("incompatible encoding receiver");
        if (args.size() == 1) {
            if (name == "GetPreamble") return byte_array(byte_view(preamble(config)));
            for (auto page : code_pages) {
                if (page.codec != config.codec) continue;
                if (name == "get_CodePage") return Value::i4(page.id);
                if (name == "get_WebName") return text(Text(page.web));
            }
        }
        if (args.size() != 2 && args.size() != 4 && args.size() != 6)
            fail("unsupported encoding overload " + name);
        const auto range = args.subspan(2);
        const auto dest = args.size() == 6 ? args.last(2) : std::span<const Value>{};
        if (name == "GetBytes" || name == "GetByteCount") {
            Text buffer;
            View input;
            if (m.signature.args[0].kind == String) input = string_view(args[1]);
            else {
                buffer = characters(args[1]);
                input = buffer;
            }
            const auto bytes = encode_text(encoding_slice(input,range),config.codec,fallback(config));
            if (name == "GetByteCount") return Value::i4(bytes.size());
            return encoding_output(byte_view(bytes),U1,config.codec,dest);
        }
        if (name == "GetString" || name == "GetCharCount" || name == "GetChars") {
            const auto bytes = byte_data(args[1]);
            auto chars = decode_text(encoding_slice(Bytes(bytes),range),config.codec,fallback(config));
            if (name == "GetCharCount") return Value::i4(chars.size());
            if (name == "GetString") return text(std::move(chars));
            return encoding_output(View(chars),Char,config.codec,dest);
        }
        fail("unsupported text encoding member " + name);
    }
