// Windows AMD64 stores the least significant byte first. Decode each lane
// explicitly so unaligned guest offsets never become typed host pointers.
    Value bit_converter(const Method& m, std::span<const Value> args) {
        if (m.signature.instance || args.empty()) fail("invalid BitConverter call");
        const auto& name = m.name;
        const auto arg = args[0];
        if (args.size() == 1) {
            if (name == "DoubleToInt64Bits" && arg.kind == Kind::Float) return {arg.bits,Kind::Long};
            if (name == "Int64BitsToDouble" && arg.kind == Kind::Long) return {arg.bits,Kind::Float};
            if (name == "SingleToInt32Bits" && arg.kind == Kind::Float) return Value::i4(lane_bits(arg,R4));
            if (name == "Int32BitsToSingle" && arg.kind == Kind::Int) return lane_value(arg.bits,R4);
            if (name == "GetBytes") {
                const auto kind = m.signature.args.front().kind;
                const auto size = primitive_size(kind);
                if (!size) fail("unsupported BitConverter.GetBytes input");
                const auto bits = kind == Boolean ? static_cast<Va>(arg.integer() != 0) : lane_bits(arg,kind);
                const auto result = sequence(size,{U1});
                auto& bytes = byte_storage(result);
                for (std::size_t i = 0; i < size; ++i) bytes[i] = static_cast<Byte>(bits>>(8*i));
                return result;
            }
        }
        const auto& bytes = byte_storage(arg);
        const auto start = args.size() > 1 ? nonnegative(args[1]) : 0;
        if (name == "ToString" && args.size() <= 3) {
            if (start && start >= bytes.size()) fault("System.ArgumentOutOfRangeException","invalid byte index");
            const auto count = args.size() == 3 ? nonnegative(args[2]) : bytes.size()-start;
            check_range(bytes.size(),start,count);
            if (count > (char_limit+1)/3) fail("managed hex string length limit");
            constexpr View digits = u"0123456789ABCDEF";
            Text result;
            result.reserve(count ? count*3-1 : 0);
            for (std::size_t i = 0; i < count; ++i) {
                if (i) result += u'-';
                const auto byte = bytes[start+i];
                result += digits[byte>>4];
                result += digits[byte&15];
            }
            return text(std::move(result));
        }
        constexpr std::string_view names[]{"","","ToBoolean","ToChar","","","ToInt16","ToUInt16",
                                           "ToInt32","ToUInt32","ToInt64","ToUInt64","ToSingle","ToDouble"};
        const auto kind = m.signature.result.kind;
        if (args.size() != 2 || kind >= std::size(names) || names[kind].empty() || name != names[kind])
            fail("unsupported BitConverter member " + name);
        if (start >= bytes.size()) fault("System.ArgumentOutOfRangeException","invalid byte index");
        const auto size = primitive_size(kind);
        check_range(bytes.size(),start,size);
        Va bits{};
        for (std::size_t i = 0; i < size; ++i) bits |= Va{bytes[start+i]} << (8*i);
        return kind == Boolean ? Value::i4(bits != 0) : lane_value(bits,kind);
    }

    static constexpr View base64_digits =
        u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static Text base64_encode(Bytes input, Va options) {
        if (options > 1) fault("System.ArgumentException","invalid base64 formatting options");
        const auto digits = 4*((input.size()+2)/3);
        const auto size = digits + (options && digits ? 2*((digits-1)/76) : 0);
        if (size > char_limit) fail("managed base64 length limit");
        Text result;
        result.reserve(size);
        for (std::size_t i = 0; i < input.size(); i += 3) {
            // 57 bytes are 76 digits. No line terminator follows the last row.
            if (options && i && i%57 == 0) result += u"\r\n";
            const auto left = input.size()-i;
            Word word = Word{input[i]} << 16;
            if (left > 1) word |= Word{input[i+1]} << 8;
            if (left > 2) word |= input[i+2];
            result += base64_digits[word >> 18];
            result += base64_digits[(word>>12)&63];
            result += left > 1 ? base64_digits[(word>>6)&63] : u'=';
            result += left > 2 ? base64_digits[word&63] : u'=';
        }
        return result;
    }
    Value base64_decode(View input) {
        std::vector<Byte> output;
        output.reserve(input.size()/4*3);
        Word word{}, padding{}, used{};
        bool done{};
        for (auto ch : input) {
            if (ch == u' ' || ch == u'\t' || ch == u'\r' || ch == u'\n') continue;
            if (done) fault("System.FormatException","data after base64 padding");
            word <<= 6;
            if (ch == u'=') {
                if (used < 2) fault("System.FormatException","misplaced base64 padding");
                ++padding;
            } else {
                const auto index = base64_digits.find(ch);
                if (index == View::npos || padding) fault("System.FormatException","invalid base64 character");
                word |= static_cast<Word>(index);
            }
            if (++used == 4) {
                output.push_back(static_cast<Byte>(word>>16));
                if (padding < 2) output.push_back(static_cast<Byte>(word>>8));
                if (!padding) output.push_back(static_cast<Byte>(word));
                done = padding != 0;
                used = word = 0;
            }
        }
        if (used) fault("System.FormatException","invalid base64 length");
        return byte_array(output);
    }
    Value convert_api(const Method& m, std::span<const Value> args) {
        if (m.signature.instance || args.empty()) fail("invalid Convert call");
        const auto& name = m.name;
        if (name == "FromBase64String" && args.size() == 1) return base64_decode(string_view(args[0]));
        if (name == "FromBase64CharArray" && args.size() == 3) {
            const auto chars = characters(args[0]);
            return base64_decode(slice(chars,nonnegative(args[1]),nonnegative(args[2])));
        }
        const auto chars = name == "ToBase64CharArray";
        if ((chars && (args.size() == 5 || args.size() == 6)) ||
            (name == "ToBase64String" && args.size() <= 4)) {
            const auto& data = byte_storage(args[0]);
            const auto start = args.size() >= 3 ? nonnegative(args[1]) : 0;
            const auto count = args.size() >= 3 ? nonnegative(args[2]) : data.size();
            if (start > data.size() || count > data.size()-start)
                fault("System.ArgumentOutOfRangeException","invalid base64 input range");
            const auto options = args.size()%2 == 0 ? args.back().integer() : 0;
            auto encoded = base64_encode(Bytes(data).subspan(start,count),options);
            if (!chars) return text(std::move(encoded));
            auto& target = require_array(args[3]);
            if (target.content.kind != Char) fail("expected base64 character destination");
            const auto dest = nonnegative(args[4]);
            if (dest > target.length() || encoded.size() > target.length()-dest)
                fault("System.ArgumentOutOfRangeException","invalid base64 destination");
            for (std::size_t i = 0; i < encoded.size(); ++i)
                target.elements[dest+i] = Value::i4(encoded[i]);
            return Value::i4(encoded.size());
        }
        fail("unsupported Convert member " + name);
    }
